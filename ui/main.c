/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <math.h>
#include <sys/wait.h>
#include <signal.h>
#include <pthread.h>
#include <stdatomic.h>
#include <ucontext.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>   /* mmap /dev/mem: read the Vol-Up GPIO pin level directly at boot */
#include <stdint.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <sys/mount.h>     /* mount(): direct SD mount fallback when the player's uevent listener won't (V2.40) */
#include <sys/stat.h>
#include <glob.h>
#include <dirent.h>      /* mkdir() for the SD mount point */
#include <linux/input.h>   /* EVIOCGKEY / KEY_MAX for the boot-time Vol-Up override */
#include <net/if.h>
#include "lvgl/lvgl.h"
#include "lvgl/src/core/lv_refr_private.h"
#include "theme.h"
#include "theme_kit.h"
#include "fontft.h"
#include "fb_pan.h"
#include "controls.h"
#include "screens.h"
#include "modes.h"
#include "receiver.h"
#include "device_names_ui.h"
#include "wifi.h"
#include "ui_wake.h"
#include "file_observer.h"
#include "radio_monitor.h"
#include "lvgl/src/misc/lv_timer_private.h"
#include "i18n.h"
#include "anim.h"
#include "ipc.h"
#include "bt_prepare.h"
#include "opustitle_worker.h"
#include "fwcaps.h"
#include "musicdb.h"
#include "prof.h"
#include "disc_touch.h"
#include "frame_trace.h"
#include "frame_clock.h"
#include "touch_scroll.h"
#include "motion.h"
#include "config.h"
#include "lastfm.h"
#include "scanner.h"
#include "playstate.h"
#include "playback.h"
#include "cast_bridge.h"
#include "cast_handoff.h"
#include "cast_ctlw.h"
#include "cast_ui.h"
#include "system.h"
#include "cast_session.h"
#include "sdio.h"
#include "cardapps.h"
#include "appstore.h"
#include "storelink.h"
#include "storerun.h"
#include "sd_theme_seed.h"
#include "theme_selection.h"
#include "custom_saver_apply.h"
#include "custom_picker_ui.h"
#include "art.h"
#include "power.h"
#include "shutdown_anim.h"
#include "airplay_sender.h"
static aps_sender g_sender;
static int g_sender_pending; static rd_receiver g_sender_target;
static int sender_dispatch(const track_state_t *, int);
static int sender_reload_ready(void);
void ui_refresh_remote_volume(void);
/* AirPlay proof build only (AIRPLAY_PROOF=1, slice P1): the production build compiles none of this and every hook below is a constant. */
#ifdef DISKOS_AIRPLAY_PROOF
#include "airplay_probe.h"
static ap_probe g_ap;
static int ap_proof_reload_ready(void); static void ap_proof_sleep_check(void); static int ap_proof_dispatch(const track_state_t *st, int playing);
#define AP_PROOF_BUSY() ap_active(&g_ap)
#define AP_PROOF_SLEEP() ap_proof_sleep_check()
#define AP_PROOF_OWNED(st, playing) ap_proof_dispatch(st, playing)
#else
#define AP_PROOF_BUSY() 0
#define AP_PROOF_SLEEP() ((void)0)
#define AP_PROOF_OWNED(st, playing) 0
#endif

void mclock_sync(int backlight_on);
void ui_np_title_scroll(int visible);
void library_jump_cancel(void);

static lv_indev_t *g_touch = NULL;
static int         g_screen_off = 0;   /* mirrors (bl_state==2), including changes before navigation;
                                          slow polls also use it to skip work while the panel is off. */
static int         g_touch_raw = -1;   /* a 2nd, RAW read-only fd on the touch evdev, used ONLY to
                                          wake a screen-off panel: LVGL coalesces a quick tap into a
                                          final RELEASED (no press edge -> no wake), so we watch the
                                          raw stream where ANY event means "a finger touched". */
/* LVGL reported this frame's press while a dialog (or the volume overlay under the finger) was up. It is set from the
 * indev PRESSED event, which LVGL sends before the pressed object's own event, so an object callback or a timer that
 * removes the dialog later in the same frame cannot hand the press to the screen behind it. */
static int g_touch_modal_press;

static void touch_modal_press_cb(lv_event_t *e){
    (void)e;
    lv_point_t p;
    lv_indev_get_point(g_touch, &p);
    g_touch_modal_press |= screen_dialog_open() ||
                           ui_volume_hit(p.x, p.y);
}

/* Manual "Sleep" (Quick Settings tile): a deliberate screen-off request. It must dim+power
 * the panel even when the auto-screensaver is Off, so it can't ride the saver_timeout>0 path.
 * g_manual_sleep is armed by ui_request_sleep(); the saver block below honours it and clears
 * it once the panel is woken (touch takes us off SCR_SAVER). */
static volatile int g_manual_sleep = 0;
static uint32_t g_manual_sleep_at = 0;
void ui_request_sleep(void){ g_manual_sleep = 1; g_manual_sleep_at = lv_tick_get(); }
int ui_screen_backlight_on(void){ return !g_screen_off; }
static int shutdown_input_blocked(void){
    pw_phase_t p = power_shutdown_phase();
    return p == PW_DRAIN || p == PW_SYNC || p == PW_HANDOFF || shutdown_anim_active();
}
static void screen_shutdown_released(int was_blocked, unsigned screen_gen,
                                     unsigned applied_seq, int *player_off){
    if(!was_blocked || shutdown_input_blocked() || !fw_power_key_driveable()) return;

    int on;
    unsigned seq, gen;
    ipc_screen_snapshot(&on, &seq, NULL, &gen);
    if(gen == screen_gen && seq != applied_seq && on >= 0)
        *player_off = !on;
}
void ui_backlight_hold(void);              /* settings.c: positive levels wait for the release */
void ui_backlight_release(int fallback);   /* settings.c: light the latest held level (else fallback) */
void ui_np_wake(void);                     /* ui.c: visible sharp-cover demand after a wake */
void ui_np_seek_refused(void);               /* ui.c: drop the scrub hold after a refused seek */
void ui_np_hold_return(const char *path, long ms); /* ui.c: show the saved time while a Beam return loads */
/* UI thread: hold drawing and brightness until wake content has caught up. The brightness hold is in settings.c's
 * ui_backlight, so every writer (callbacks included) waits for the repaint; release lights the latest level. */
static int g_draw_dark;
static void draw_set_dark(int dark){
    if(dark == g_draw_dark) return;
    lv_display_t *d = lv_display_get_default();
    if(!d) return;
    g_draw_dark = dark;
    frame_clock_dark(dark);
    if(dark){
        touch_scroll_cancel();
        albumwall_drag_cancel();
        screen_backdrag_abort();
        saver_dark();   /* a Custom lock-screen image and its overlay are deleted before the panel goes dark */
        custom_picker_dark();   /* an open GIF preview stops decoding and gives back its card lease before the panel goes dark */
        /* Discard pending redraws before disabling the queue, including a saver pop. */
        lv_inv_area(d, NULL);
        lv_display_enable_invalidation(d, 0);
        lv_timer_pause(lv_display_get_refr_timer(d));
        ui_backlight_hold();
    } else {
        lv_display_enable_invalidation(d, 1);
        lv_obj_invalidate(lv_display_get_screen_active(d));
        lv_obj_invalidate(lv_display_get_layer_bottom(d));
        lv_obj_invalidate(lv_display_get_layer_top(d));
        lv_obj_invalidate(lv_display_get_layer_sys(d));
        frame_clock_refresh(true);
        ui_backlight_release(ui_effective_brightness());
    }
}
static int g_library_check = 0, g_library_reload = 0, g_library_refreshing = 0;
void ui_library_check(void){ if(!g_library_refreshing) g_library_check = 1; }
static void wake_backlight(int v){ ui_library_check(); ui_backlight(v); }   /* a wake's light: held by ui_backlight while dark */
void albumwall_poll_sync(int lit);
static lv_obj_t   *g_dbgdot = NULL;
static int         g_dbg = 0;          /* show tap dot (only if /usr/data/touch_dbg) */

/* On Now Playing the seek ring fills the screen, so a seek can start anywhere.
 * A navigation swipe (back / hub) is told apart from a seek by being a LONG,
 * STRAIGHT, horizontal slide - a seek drag follows the ring's curve, so it is
 * shorter and/or carries a vertical component. */
#define NP_NAV_DIST 95    /* min horizontal travel for a back/hub swipe on NP (eased from 110) */
#define NP_NAV_STRAIGHT 3 /* require |dx| > this * |dy| (nearly horizontal) */
static int g_swipe_thresh = SWIPE_THRESH_DEFAULT;   /* cached for the hot loop */

int ui_get_swipe_thresh(void){ return g_swipe_thresh; }
/* How far the current / last touch travelled from where it went down (px, the larger axis). LVGL still reports a
 * CLICKED on release after a swipe that didn't scroll anything, so a tap target a swipe happens to start on (Home's
 * full-width weather line) fired alongside the swipe - Weather opened over the page swiped to. Tap handlers that sit
 * under swipe gestures check this and ignore a press that was really a swipe. */
static int g_press_sx, g_press_sy, g_press_lx, g_press_ly;
int ui_press_travel(void){
    /* the release can arrive in the same read as the last movement, and CLICKED runs (inside lv_timer_handler) before
     * the main loop records it - so fold in the position LVGL itself is processing right now */
    lv_indev_t *in = lv_indev_active();
    if(in){ lv_point_t p; lv_indev_get_point(in, &p); if(p.x >= 0 && p.x < 360 && p.y >= 0 && p.y < 360){ g_press_lx = p.x; g_press_ly = p.y; } }
    int dx = g_press_lx - g_press_sx, dy = g_press_ly - g_press_sy;
    if(dx < 0) dx = -dx;
    if(dy < 0) dy = -dy;
    return dx > dy ? dx : dy;
}

/* idle mirror for the prewarm worker: 1 once the screen has dimmed/off (saver), i.e.
 * the user isn't actively looking. Updated each main-loop iteration from bl_state.
 * _Atomic: written here (main thread), read by the prewarm worker thread. */
static _Atomic int g_bl_idle = 0;
int ui_main_is_idle(void){ return g_bl_idle; }
void ui_apply_swipe_thresh(int px){   /* live, no flash write */
    if(px < 20) px = 20;
    if(px > 200) px = 200;
    g_swipe_thresh = px;
}
void ui_set_swipe_thresh(int px){     /* live + persist */
    ui_apply_swipe_thresh(px);
    cfg_set_int("swipe_thresh", g_swipe_thresh);
}
static void swipe_thresh_load(void){
    ui_apply_swipe_thresh(cfg_get_int("swipe_thresh", SWIPE_THRESH_DEFAULT));   /* same clamp as the setter */
}

static void dbgdot_init(void){
    g_dbgdot = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_dbgdot);
    lv_obj_set_size(g_dbgdot, 26, 26);
    lv_obj_set_style_radius(g_dbgdot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(g_dbgdot, TC(FIXED_DEBUG_TOUCH), 0);
    lv_obj_set_style_bg_opa(g_dbgdot, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(g_dbgdot, TC(OUTLINE_BRIGHT), 0);
    lv_obj_set_style_border_width(g_dbgdot, 2, 0);
    lv_obj_add_flag(g_dbgdot, LV_OBJ_FLAG_HIDDEN);
    lv_obj_clear_flag(g_dbgdot, LV_OBJ_FLAG_CLICKABLE);
}

static void go_settings(void){ screen_show(SCR_SETTINGS); }

/* small sysfs int reader (backlight brightness/bl_power polling for the power-button rail fix). */
static int read_int_file(const char *path){
    FILE *f = fopen(path, "r"); if(!f) return -1;
    int v = -1; if(fscanf(f, "%d", &v) != 1) v = -1; fclose(f); return v;
}

/* The power button belongs to the player (it grabs event0). A short press toggles the player's screen: to sleep it
 * suspends the LCD panel (SUSPEND_CMD on /dev/lcd_st77916) and the touch chip (CST8xx) and writes brightness 0; to wake
 * it resumes both and writes its own saved level (mq_player V2.57 lcd_handler.c / echo_panel_sleep_in / _out strings;
 * device-measured 2026-10-07: 6 -> 0 -> 9). diskOS can only follow: brightness is the one trace it can read, and a
 * backlight lit over a sleeping panel shows nothing (device test 2026-10-07: a "wake" on the 0 write flashed and went
 * black). So: the player sleeping (0) powers diskOS's rail down; the player waking (its level after a 0) lights the
 * screen at the USER's level (it came back at the player's 9 instead of the user's 23). After diskOS's own Screen Off
 * (rail down, panel still awake) the first press only sleeps the panel and the second wakes it. A write that is neither
 * (the player rewriting a level while awake) keeps diskOS's level. A press that writes the value already there is
 * invisible here (e.g. a user level equal to the player's). */
typedef struct { int seen; int player_off; unsigned off_seq; } powerkey_t;
    /* seen: brightness last seen; player_off: panel asleep; off_seq: diskOS's write count when it went to sleep */
enum { PK_NONE, PK_OFF, PK_WAKE, PK_RELEVEL };
/* ours / ours_seq: the value and write count of diskOS's own brightness writes. After a player sleep, a level is the
 * player's wake unless diskOS has written since (its startup write, a tap) - so a player level that EQUALS the
 * user's still wakes the screen. */
static int powerkey_step(powerkey_t *k, int cbr, int ours, unsigned ours_seq, int dark){
    if(cbr < 0 || cbr == k->seen) return PK_NONE;
    k->seen = cbr;
    if(cbr == 0){ k->player_off = 1; k->off_seq = ours_seq; return dark ? PK_NONE : PK_OFF; }   /* panel asleep */
    if(k->player_off){
        if(cbr == ours && ours_seq != k->off_seq) return PK_NONE;     /* diskOS's own write while the panel sleeps */
        k->player_off = 0; return PK_WAKE;                    /* panel awake again: light it at the user's level */
    }
    if(cbr == ours) return PK_NONE;                            /* our own write landing */
    return PK_RELEVEL;                                         /* the player rewrote a level - keep ours */
}
/* Zero during early boot may precede the player's first level. Prefer a lit boot if uptime is unknown too.
 * After a conservative 150s boot window, preserve zero so an equal-level wake remains observable. */
static int powerkey_defer_startup(int brightness){
    if(brightness != 0 || fw_power_key_driveable()) return 0;
    double up = -1; FILE *f = fopen("/proc/uptime", "r");
    if(f){ if(fscanf(f, "%lf", &up) != 1) up = -1; fclose(f); }
    return up > 150.0;
}
/* V2.57: one player screen frame (aa23 0 = it slept its panel and touch, 1 = it woke them) -> what diskOS does.
 * Dark with the player awake can only be diskOS's own Screen Off, so a sleep frame then is a press meant to WAKE:
 * the player is asked to undo its sleep (SF_INJECT; its wake frame follows), unless it is powering off. The press is
 * sent only after the player's sleep has finished (~240 ms: two 120 ms waits after the frame) and only if no newer
 * screen frame came in meanwhile (a USB plug or a library scan can wake the player on its own; a toggle then would
 * put it back to sleep). That narrows, but cannot close, the window for such a wake - an event already queued in
 * the key device cannot be recalled. */
enum { SF_NONE, SF_OFF, SF_WAKE, SF_INJECT };
static int screen_frame_step(int on, int bl_state, int *player_off, int poweroff_inhibit){
    if(on){ *player_off = 0; return SF_WAKE; }
    int own_off = bl_state == 2 && !*player_off;
    *player_off = 1;
    if(own_off) return poweroff_inhibit ? SF_NONE : SF_INJECT;
    return SF_OFF;
}
/* One short power-button press into the player's key device (V2.57: mq_player reads event0 "x2000_key" without a
 * grab and toggles its screen on EV_KEY 265 value 1). Used only to undo the
 * player's sleep after a press that was meant to wake diskOS's own Screen Off, so the player and diskOS agree on
 * whether the screen is on. Never codes 264 (power-off) or a held key. 1 = written. */
static int power_key_inject(void){
    char path[64], name[32];
    for(int i = 0; i < 8; i++){
        snprintf(path, sizeof path, "/sys/class/input/event%d/device/name", i);
        FILE *f = fopen(path, "r"); if(!f) continue;
        int got = fgets(name, sizeof name, f) != NULL; fclose(f);
        if(!got || strncmp(name, "x2000_key", 9) || (name[9] && name[9] != '\n')) continue;
        snprintf(path, sizeof path, "/dev/input/event%d", i);
        int fd = open(path, O_WRONLY | O_NONBLOCK | O_CLOEXEC);
        if(fd < 0) return 0;
        struct input_event ev[4]; memset(ev, 0, sizeof ev);
        ev[0].type = EV_KEY; ev[0].code = 265; ev[0].value = 1;  ev[1].type = EV_SYN; ev[1].code = SYN_REPORT;
        ev[2].type = EV_KEY; ev[2].code = 265; ev[2].value = 0;  ev[3].type = EV_SYN; ev[3].code = SYN_REPORT;
        int ok = write(fd, ev, sizeof ev) == (ssize_t)sizeof ev;
        close(fd);
        fprintf(stderr, "power key: %s a press to wake the player's screen\n", ok ? "sent" : "could not send");
        return ok;
    }
    return 0;
}
/* the dimmed level: the vinyl art-showcase saver keeps the user's brightness, everything else crushes to 6 */
static int dim_level(void){
    int dim = ui_effective_brightness();
    if(dim > 6 && !(screen_current() == SCR_SAVER && saver_wants_bright())) dim = 6;
    return dim;
}

/* "19:42" or "7:42 PM" per the 24-Hour Time setting. */
static void clock_hm(const struct tm *lt, char *out, int cap){
    if(cfg_get_int("time_24h", 1)){
        strftime(out, cap, "%H:%M", lt);
    } else {
        strftime(out, cap, "%I:%M %p", lt);   /* 12-hour with AM/PM */
        if(out[0]=='0') memmove(out, out+1, strlen(out)); /* drop leading zero */
    }
}
static void clock_tick(lv_timer_t *t){
    (void)t;
    time_t now = time(NULL);
    struct tm lt; localtime_r(&now, &lt);
    char hm[12], date[24];
    clock_hm(&lt, hm, sizeof hm);
    strftime(date, sizeof date, "%a %d %b", &lt);
    home_set_clock(hm, date);
    saver_set_clock(hm, date);
}
void ui_clock_refresh(void){ clock_tick(NULL); }
/* The time of day age_ms ago, in the clock's format ("7:42 PM" / "19:42"); "5 min ago" while the clock
 * is not set yet (before 2024), so an unset clock never shows a 1970 time. */
void ui_clock_text_ago(uint64_t age_ms, char *out, int cap){
    time_t now = time(NULL);
    if(now < 1704067200){
        unsigned min = (unsigned)(age_ms / 60000u);
        if(min) snprintf(out, cap, tr("%u min ago"), min); else snprintf(out, cap, "%s", tr("just now"));
        return;
    }
    time_t when = now - (time_t)(age_ms / 1000u);
    struct tm lt; localtime_r(&when, &lt);
    clock_hm(&lt, out, cap);
}

/* Status indicators: poll battery (cw221X fuel gauge), wifi (wlan0 has an IP),
 * and bt (any active HCI connection) from sysfs/tools, push to the home row.
 * One short popen on a slow timer - battery/link state changes slowly. */
/* battery + wifi read directly (no shell spawn); only BT keeps a light call since the
 * device exposes no sysfs connection indicator and the HCI ioctl layout is fragile. */
static void status_poll_cb(lv_timer_t *t){
    (void)t;
    /* Runs on the fast (3s) timer so charging/battery/wifi track plug/unplug promptly. */
    dnui_radio();
    int batt = -1, charging = 0, wifi = 0, bt;

    batt = power_battery_capacity();
    /* One answer for the bolt, the idle power-off hold and the art prewarm (power.h power_charging): the stock player's
     * own charging report (aa1f) once one has arrived, before that the gauge's current_now > 0 (this cw221X exposes no
     * `status` node; current_now reads 1 while charging, 0 on battery, live-probed 2026-08-11, and also 0 at full charge
     * and at the Charging Limit). Unknown (-1) = no report and no current_now reading. */
    long cur = POWER_CURRENT_UNREADABLE; int report = -1;
    int known = power_charging(&cur, &report);
    charging = known > 0;
    power_battery_observe(batt, power_battery_charging_decide(known, cur));
    power_chargeoff_observe(batt);   /* the Charging dialog's percentage, while it is up */
    {   /* diskos_boot.log: one line whenever the answer or where it comes from changes (at most once per poll) */
        static int last_known = -2, last_source = -1;
        int source = report >= 0;
        if(known != last_known || source != last_source){
            last_known = known; last_source = source;
            char now_txt[24];
            if(cur == POWER_CURRENT_UNREADABLE) snprintf(now_txt, sizeof now_txt, "unreadable");
            else snprintf(now_txt, sizeof now_txt, "%ld", cur);
            if(source) fprintf(stderr, "charge: %s from the stock report (aa1f %d); current_now=%s capacity=%d\n",
                               known ? "charging" : "not charging", report, now_txt, batt);
            else fprintf(stderr, "charge: %s from current_now=%s (no stock report yet); capacity=%d\n",
                         known > 0 ? "charging" : known == 0 ? "not charging" : "unknown", now_txt, batt);
        }
    }
    /* A failed observation holds idle briefly, then gives a full countdown.
     * Repeated failures must not renew either the grace or that countdown. */
    static int sample_unknown, sample_expired;
    static uint32_t sample_failed_at;
    uint32_t now=lv_tick_get();
    if(known>=0){
        sample_unknown=sample_expired=0;
        power_set_hold(POWER_HOLD_EXTERNAL,charging);
    } else {
        if(!sample_unknown){
            sample_unknown=1; sample_expired=0; sample_failed_at=now;
            power_idle_reset(); power_set_hold(POWER_HOLD_EXTERNAL,1);
        }
        if(!sample_expired && now-sample_failed_at>=30000u){
            sample_expired=1;
            power_set_hold(POWER_HOLD_EXTERNAL,0); power_idle_reset();
        }
    }

    wifi=wifi_connectivity()==1; /* certified worker snapshot, including association and DHCP ownership */

    /* The BT icon reads controller presence and rfkill from sysfs. */
    bt = bt_radio_on();

    home_set_status(batt, charging, wifi, bt);
    custom_ov_feed_battery(batt, charging);   /* the Custom overlay reuses this read (no-op without a group) */
}
void ui_status_refresh(void){ status_poll_cb(NULL); }

/* Persistent clock: the device has a (backed) RTC but the boot init never loads
 * it, so the system clock starts at the 2020 kernel default. Like stock
 * mq_player, load the system clock FROM the RTC at startup (offline-safe) and
 * write it BACK periodically so the RTC stays current (ntpd corrects the system
 * clock when WiFi is up, and that corrected time then gets saved to the RTC). */
static int run_bounded(char *const argv[], int timeout_ms);   /* defined below (killable child + hard timeout) */
static void hwclock_save_tick(lv_timer_t *t);   /* defined below: starts the RTC save WITHOUT waiting for it */

/* ---- IPC command frames (decoded from mq_player's command table @0x7b7c90
 * and live-verified against the player log oracle) --------------------------
 * Frame = TAG(4) + LEN(4hex total strlen) + DATA.  DATA field classes:
 *   class1: <idx 4hex>          + string
 *   class2: <f1 4hex><f2 4hex>  + string
 * SEEK     : 0103 (class2) <ms hi16><ms lo16>   e.g. 0103001000001388 = 5000ms  [VERIFIED]
 * PLAY     : 0100 (class2) <startpos-1 4hex><list_type 4hex><name>             [VERIFIED]
 *            list_type 0001=all-songs 0002=artist 0003=album 0006=favourites
 *            000A=genre (0000=resume current, no rebuild); player rebuilds
 *            LIST_SONG_0 from SONG via its own SQL, then starts at the track.
 * WORKMODE : 0102 000C <4-hex mode>   (Roon loop/shuffle; no-op in LOCAL - verify by ear)
 * EQ       : 0689 000C <4-hex preset> (selector - verify)
 * RESCAN   : 0622000C0001 (NAS-family; unverified) */
int ui_local_playback_allowed(void);   /* defined with the launch verdict, below */
static void route_loss_invalidate_seek(void);
/* The track a seek was sent for: ui_book_user_seeked saves an orphaned book's seek only for THAT track. */
static track_state_t g_user_seek_state;
static long g_user_seek_target = -1;
static playstate_t g_ps = { -1, 0 };
static playstate_seek_t g_ps_seek;
static track_state_t g_ps_seek_track;

static void local_seek_sent(const track_state_t *st){
    if(playback_source() != PB_SRC_LOCAL || ui_get_source_mode() != 0 ||
       ui_receiver_in_use() || ui_cast_session_active()) return;
    g_ps_seek_track = *st;
    playstate_seek_sent(&g_ps_seek, lv_tick_get(), st->pos_seq,
                        st->have_track && ui_is_playing());
}

static int local_playstate(const track_state_t *st){
    if(g_ps_seek.active &&
       (playback_source() != PB_SRC_LOCAL || ui_get_source_mode() != 0 ||
        ui_receiver_in_use() || ui_cast_session_active() || !st->have_track ||
        st->player_generation != g_ps_seek_track.player_generation ||
        st->playback_token != g_ps_seek_track.playback_token ||
        strcmp(st->path, g_ps_seek_track.path))){
        g_ps_seek.active = 0;
        playstate_reset(&g_ps);
    }
    return playstate_seek_playing(&g_ps, &g_ps_seek, st->have_track,
                                  st->position_ms, st->pos_seq,
                                  lv_tick_get(), 1600, 0);
}

int ui_seek_to(long ms){
    g_user_seek_target = -1;
    route_loss_invalidate_seek();
    /* A seek drives the player's current (card-backed) track, so it is card access like any other: never
     * before this boot's launch verdict qualified the player, and never while SD access is held. */
    if(!ui_local_playback_allowed()) return -1;
#ifdef DISKOS_TEST_OUTPUTS
    if(!modes_usb_playback_ready()) return -1;
#endif
    if(ms < 0) ms = 0;
    track_state_t sought;
    ipc_get_state(&sought);
    char f[32]; snprintf(f, sizeof f, "01030010%08lX", (unsigned long)ms);
    int rc = ipc_send_cmd(f);   /* 0 = queued OK, -1 = send failed */
    if(rc == 0){
        g_user_seek_state = sought;
        g_user_seek_target = ms;
        local_seek_sent(&sought);
    }
    fprintf(stderr,"seek %ldms -> %s (rc=%d)\n", ms, f, rc); fflush(stderr);
    return rc;
}
int ui_output_seek(long ms, unsigned gen, const track_state_t *st){
    if(!ui_local_playback_allowed()) return -1;
    int rc = ipc_seek_if_current(ms, gen, st->playback_token);
    if(rc == 0) local_seek_sent(st);
    return rc;
}
int ui_apply_eq(int preset){
    /* 0..10 = built-in presets (off..retro, sibilance 1/2); 11..20 = user/custom PEQ slots
     * (User 1 = 11). Cap at 20 so the custom EQ can select its slot. Returns the send rc
     * (<0 = the 0689 select never reached the player) so the editor can report honestly. */
    if(preset < 0) preset = 0;
    if(preset > 20) preset = 20;
    char f[16]; snprintf(f, sizeof f, "0689000C%04X", preset);
    int rc = ipc_send_cmd(f);
    fprintf(stderr,"eq %d -> %s\n", preset, f); fflush(stderr);
    return rc;
}
/* Central EQ selection used by the drawer, Settings, Tune and the editor so all four stay in sync.
 * Applies the preset, and ONLY on a successful send persists eq_preset + remembers the last non-off
 * preset (eq_last) for the drawer's A/B toggle. Returns 0 on success, -1 if the send failed (nothing
 * persisted, so callers can keep their previous state). */
int ui_eq_select(int preset){
    if(preset < 0) preset = 0;
    if(preset > 20) preset = 20;
    if(ui_apply_eq(preset) < 0) return -1;
    cfg_begin();
    if(preset > 0) cfg_set_int_deferred("eq_last", preset);
    cfg_set_int_deferred("eq_preset", preset);
    cfg_commit();   /* rollback both keys on failure; the save-error poll reports it */
    return 0;
}

/* --- Audio/DAC cluster (commands reverse-engineered 2026-06-30, RE_CATALOGUE section 5c) ---------
 * These apply LIVE only; the player persists to SYSCONFIG on shutdown, not on the command.
 * So diskOS owns persistence: settings.c stores the chosen value in diskos.conf and we
 * re-send the commands once the player is ready (ui_reapply_audio). A value of -1 in cfg =
 * "unmanaged / System default" -> we send nothing (don't change the user's sound). */
void ui_set_dre(int on){        if(on<0) return; ipc_send_cmd(on   ? "0812000C0000" : "0812000C0001"); }  /* on=0000, off=0001 */
void ui_set_gain(int high){     if(high<0) return; const char *tag=fw_gain_tag(); if(!tag){ fprintf(stderr,"gain: unverified firmware (MAIN_OS_VER=%d) -> not sending\n", fw_os_ver()); return; } char f[16]; snprintf(f,sizeof f,"%s000C%04X", tag, high?1:0); ipc_send_cmd(f); } /* Low=0, High=1; tag firmware-gated (V2.09=0645, V2.28=0649); fail closed on unknown fw */
static void route_loss_invalidate_seek(void);
void ui_set_output(int spdif){  if(spdif<0) return; route_loss_invalidate_seek(); modes_output_switch(spdif ? OUT_SPDIF : OUT_INTERNAL); } /* stop -> 0666 route -> 0657 -> resume, see modes.c */
void ui_set_dac_filter(int idx){ if(idx<0||idx>5) return; char f[16]; snprintf(f,sizeof f,"0653000C%04X",idx); ipc_send_cmd(f); }
/* ReplayGain / volume-levelling: 0718. diskOS saves 0=Off 1=Track 2=Album; stock V2.40/V2.57 mq_player reads the
 * album gain for 1 and the track gain for 2 (its own menu order Off/Album/Track), so 1 and 2 swap on the wire. */
int ui_set_replay_gain(int v){ if(v<0||v>2) return -1; if(v) v = 3 - v; char f[16]; snprintf(f,sizeof f,"0718000C%04X",(unsigned)v); return ipc_send_cmd(f); }
/* more settings decoded 2026-06-30 (RE_CATALOGUE section 5d) - config/mixer commands, applied on
 * live user change only (never blind-sent at boot). */
void ui_set_gapless(int on){   if(on<0) return; ipc_send_cmd(on ? "0647000C0001" : "0647000C0000"); }
/* Artist / Album Artist grouping (0648, the player's ARTIST_CLASS_TYPE): the player builds its artist queues with it,
 * so the Artists view switches with it. Returns 0 sent, -1 not sent (unknown firmware or the send failed). */
int ui_set_artist_class(int album_artist){
    if(!fw_artist_class_settable()){ fprintf(stderr, "artist class: unverified firmware (MAIN_OS_VER=%d)\n", fw_os_ver()); return -1; }
    if(ipc_send_cmd(album_artist ? "0648000C0001" : "0648000C0000") < 0) return -1;
    mdb_set_artist_mode(album_artist);
    library_artist_mode_changed();
    return 0;
}
/* Play Through Folders (0687): at the end of an artist/album/folder/genre queue the player continues with the next
 * one (folder_jump_server; list once / shuffle / list loop only). Returns 0 sent, -1 not (firmware or send). */
int ui_set_folder_jump(int on){
    if(!fw_folder_jump_settable()){ fprintf(stderr, "folder jump: unverified firmware (MAIN_OS_VER=%d)\n", fw_os_ver()); return -1; }
    return ipc_send_cmd(on ? "0687000C0001" : "0687000C0000") < 0 ? -1 : 0;
}
/* Track Numbers: diskOS draws them itself; 064d only keeps the player's saved TRACK_DISPLAY in step with it. */
void ui_set_track_display(int on){ if(fw_track_display_settable()) ipc_send_cmd(on ? "064d000C0001" : "064d000C0000"); }
int ui_set_memory(int mode){  if(mode<0||mode>2) return -1; char f[16]; snprintf(f,sizeof f,"0684000C%04X",mode); return ipc_send_cmd(f); }
void ui_set_maxvol(int v){     if(v<0) v=0; if(v>120) v=120; char f[16]; snprintf(f,sizeof f,"0711000C%04X",v); ipc_send_cmd(f); }
/* balance: v in -N..+N; 0=center, v>0 -> 0x00NN (one side), v<0 -> 0x01NN (other side). */
void ui_set_balance(int v){ if(v < -10 || v > 10) return;   /* enforce UI range; avoids -INT_MIN UB */
                            int fv = (v>0) ? (v & 0xFF) : (v<0) ? (0x0100 | ((-v) & 0xFF)) : 0;
                            char f[16]; snprintf(f,sizeof f,"0713000C%04X",fv); ipc_send_cmd(f); }

/* ---- Bluetooth audio output routing (live-captured from working stock mq_ui) --------------
 * Follow stock's pre-stop/mode/work/BT-init/route/work/codec/volume transition. The
 * out_dev=LOCAL(6) pre-stop normalizes player state before out_dev=BT(2), avoiding the
 * observed mq_player crash/reboot. Codec VALUE1=0 is SBC; keep the MAC payload so the
 * frame shape matches stock. Pause/seek/play resumes the current track after routing.
 * g_route_mac = the MAC we've routed to ("" = local/analog; kept for validation + dedup). */
static char g_route_mac[20] = "";
static int g_startup_route_checked = 0;
static void route_uppercase(const char *in, char *out, int cap);
#ifndef ROUTE_STATE_PATH
#define ROUTE_STATE_PATH "/tmp/.diskos-ui/route"
#endif
#ifndef ROUTE_STATE_DIR
#define ROUTE_STATE_DIR "/tmp/.diskos-ui"
#endif
#ifndef ROUTE_STATE_UID
#define ROUTE_STATE_UID 0
#endif
#ifndef ROUTE_PROC_ROOT
#define ROUTE_PROC_ROOT "/proc"
#endif
/* /proc start time distinguishes a surviving player from a reused PID. The IPC
 * generation is recorded for diagnosis, but resets when the UI process restarts. */
static int route_player_identity(long *pid, unsigned long long *start){
    DIR *dir = opendir(ROUTE_PROC_ROOT);
    if(!dir) return -1;
    int seen = 0, found = 0;
    struct { long pid, parent; unsigned long long start; } who[16];
    struct dirent *ent;
    while((ent = readdir(dir))){
        char *end; errno = 0;
        long p = strtol(ent->d_name, &end, 10);
        if(errno || p <= 0 || *end) continue;
        char path[256];
        if(snprintf(path, sizeof path, "%s/%ld/stat", ROUTE_PROC_ROOT, p) >= (int)sizeof path) continue;
        FILE *f = fopen(path, "r");
        if(!f) continue;
        char line[1024]; int ok = fgets(line, sizeof line, f) != NULL && strchr(line, '\n') != NULL;
        fclose(f);
        if(!ok) continue;
        char *lp = strchr(line, '('), *rp = strrchr(line, ')');
        if(!lp || !rp || rp <= lp || (size_t)(rp-lp-1) != strlen("mq_player") ||
           strncmp(lp+1, "mq_player", rp-lp-1) || rp[1] != ' ') continue;
        char *save = NULL, *tok = strtok_r(rp+2, " \n", &save);
        if(!tok || tok[0] == 'Z' || tok[0] == 'X') continue;
        long ppid = save ? strtol(save, NULL, 10) : 0;
        for(int field=3; field<22 && tok; field++) tok = strtok_r(NULL, " \n", &save);
        if(!tok) continue;
        errno = 0;
        unsigned long long ticks = strtoull(tok, &end, 10);
        if(errno || !ticks || *end) continue;
        if(seen == (int)(sizeof who / sizeof who[0])){ found = 2; break; }
        who[seen].pid = p; who[seen].parent = ppid; who[seen].start = ticks; seen++;
    }
    /* A command the player starts keeps the name mq_player until its exec: a child of a listed process is not a second player. */
    for(int i = 0; i < seen && found < 2; i++){   /* two left = ambiguous player ownership: never persist a route */
        int child = 0;
        for(int j = 0; j < seen; j++) if(who[j].pid == who[i].parent) child = 1;
        if(child) continue;
        *pid = who[i].pid; *start = who[i].start;
        found++;
    }
    closedir(dir);
    return found == 1 ? 0 : -1;
}
static int route_state_dir(int create){
    struct stat st;
    if(create && mkdir(ROUTE_STATE_DIR, 0700) < 0 && errno != EEXIST) return 0;
    return lstat(ROUTE_STATE_DIR, &st) == 0 && S_ISDIR(st.st_mode) &&
           st.st_uid == ROUTE_STATE_UID && (st.st_mode & 07777) == 0700;
}
static void route_state_remove(void){ if(route_state_dir(0)) (void)unlink(ROUTE_STATE_PATH); }
static void route_state_save(const char *mac){
    if(!route_state_dir(1)) return;
    long pid; unsigned long long start;
    if(route_player_identity(&pid, &start) < 0){ route_state_remove(); return; }
    char data[128];
    int n = snprintf(data, sizeof data, "pid=%ld start=%llu gen=%u mac=%s\n",
                     pid, start, ipc_generation(), mac);
    if(n <= 0 || n >= (int)sizeof data){ route_state_remove(); return; }
    char tmp[sizeof ROUTE_STATE_PATH + 16];
    if(snprintf(tmp, sizeof tmp, "%s.XXXXXX", ROUTE_STATE_PATH) >= (int)sizeof tmp){ route_state_remove(); return; }
    int fd = mkstemp(tmp);
    if(fd < 0){ route_state_remove(); return; }
    size_t pos = 0;
    while(pos < (size_t)n){ ssize_t w = write(fd, data+pos, (size_t)n-pos);
        if(w < 0 && errno == EINTR) continue;
        if(w <= 0) break;
        pos += (size_t)w;
    }
    int ok = pos == (size_t)n && fchmod(fd, 0600) == 0;
    close(fd);
    if(!ok || rename(tmp, ROUTE_STATE_PATH) != 0){ unlink(tmp); route_state_remove(); }
}
/* Return 1 only for this running player. Any other file is discarded. */
static int route_state_restore(void){
    if(!route_state_dir(0)) return 0;
    int fd = open(ROUTE_STATE_PATH, O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if(fd < 0){ if(errno != ENOENT) route_state_remove(); return 0; }
    struct stat st;
    char data[128]; ssize_t n = -1;
    if(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == ROUTE_STATE_UID &&
       (st.st_mode & 07777) == 0600 && st.st_size > 0 && st.st_size < (off_t)sizeof data)
        n = read(fd, data, sizeof data);
    close(fd);
    if(n <= 0 || n >= (ssize_t)sizeof data || n != st.st_size || memchr(data, 0, (size_t)n)){
        route_state_remove(); return 0;
    }
    data[n] = 0;
    long pid = -1, current_pid; unsigned long long start = 0, current_start;
    unsigned gen; char mac[20], canonical[128];
    if(sscanf(data, "pid=%ld start=%llu gen=%u mac=%19s", &pid, &start, &gen, mac) != 4 ||
       snprintf(canonical, sizeof canonical, "pid=%ld start=%llu gen=%u mac=%s\n", pid, start, gen, mac) <= 0 ||
       strcmp(data, canonical) || pid <= 0 || !start ||
       route_player_identity(&current_pid, &current_start) < 0 ||
       pid != current_pid || start != current_start){ route_state_remove(); return 0; }
    char norm[20]; route_uppercase(mac, norm, sizeof norm);
    if(strlen(norm) != 17){ route_state_remove(); return 0; }
    for(int i=0;i<17;i++){
        if((i+1)%3 == 0 ? norm[i] != ':' :
           !((norm[i]>='0'&&norm[i]<='9') || (norm[i]>='A'&&norm[i]<='F'))){
            route_state_remove(); return 0;
        }
    }
    snprintf(g_route_mac, sizeof g_route_mac, "%s", norm);
    return 1;
}
static int g_playing = 0;   /* published each tick by the main loop's play/pause inference; the routing
                             * fns read THIS, not the raw st.state (which reports 0 while playing). */
/* After a player restart, the fresh player runs a ~7s late-init on its mode-control thread that can
 * overwrite an output route sent too early. The v2.40 local-init already waits this out (localplayer_workmode_cb
 * settles ~9s). BT routing must wait the same window: a speaker's bluealsa PCM is already present, so a
 * route sent within the window can be reverted to local by the player's late init - leaving g_route_mac +
 * g_bt_autorouted latched while the player is actually on analog (no recovery). An EXPLICIT armed flag (not
 * a bare deadline) avoids a false "settling" when lv_tick_get()'s absolute CLOCK_MONOTONIC ms sits in the
 * upper half of the 32-bit range; it disarms itself once the window passes. Set on each reconnect; the
 * automatic routes wait for a current reply before starting this window. Explicit and automatic BT routes wait for the
 * replacement player's reply and settle window. */
static int      g_settle_armed = 0;
static uint32_t g_settle_until = 0;
static unsigned g_settle_gen;
static int g_settle_started;
int ui_player_settling(void){
    unsigned gen;
    int confirmed = ipc_confirmed_snapshot(&gen);
    if(gen != g_settle_gen) return 1;
    if(!g_settle_armed) return 0;
    if(!confirmed) return 1;
    if(!g_settle_started){ g_settle_started = 1; g_settle_until = lv_tick_get() + 9000; }
    if((int32_t)(lv_tick_get() - g_settle_until) >= 0){ g_settle_armed = 0; return 0; }   /* window passed -> disarm */
    return 1;
}
static void route_uppercase(const char *in, char *out, int cap){
    int j=0; for(int i=0; in[i] && j<cap-1; i++){ char c=in[i]; if(c>='a'&&c<='z') c-=32; out[j++]=c; } out[j]=0;
}
const char *ui_route_mac(void){ return g_route_mac; }   /* device the player is routed to ('' = local) */
int ui_local_playback_allowed(void);
int ui_get_source_mode(void);
static int route_send(const char *f, int automatic, unsigned gen){
    if(!automatic && (!strcmp(f, "0666000C0002") || !strcmp(f, "06d5000C0006") || !strncmp(f, "0715", 4)))
        return ipc_send_bt_user(f, gen);
    return automatic ? ipc_send_automatic(f, gen) : ipc_send_cmd(f);
}
static int route_seek(long ms, int automatic, unsigned gen){
    if(!automatic) return ui_seek_to(ms);
    track_state_t sought;
    ipc_get_state(&sought);
    char f[32]; if(ms < 0) ms = 0;
    snprintf(f, sizeof f, "01030010%08lX", (unsigned long)ms);
    int rc = ipc_send_automatic(f, gen);
    if(rc == 0) local_seek_sent(&sought);
    return rc;
}
/* Loss has two independent lifetimes: an accepted teardown must finish, while
 * user intent can revoke its position at any time. A stopped player cannot seek
 * (V2.57 0x458710 mask 0x16); hand position to a user-driven resume instead. */
static struct {
    int pending, accepted, seek_valid, local_dirty;
    unsigned gen, transport;
    char mac[20];
    track_state_t state;
} g_route_loss;
static struct {
    int pending, started, sent;
    unsigned gen, transport, report, pos_seq;
    uint32_t deadline, probe_at;
    track_state_t state;
} g_route_resume;
unsigned ipc_resume_playing_report(void);
static void route_loss_invalidate_seek(void){
    g_route_loss.seek_valid = 0;
    memset(&g_route_resume, 0, sizeof g_route_resume);
}
static void route_loss_reset(void){ memset(&g_route_loss, 0, sizeof g_route_loss); }
int ui_route_bt_loss_accepted(void){
    return g_route_loss.pending && g_route_loss.accepted &&
           g_route_loss.gen == ipc_generation() && !strcmp(g_route_loss.mac, g_route_mac);
}
static int route_same_track(const track_state_t *st, const track_state_t *saved){
    return !strcmp(st->path, saved->path) &&
           st->song_id_valid == saved->song_id_valid && st->song_id_raw == saved->song_id_raw &&
           st->pos_id_valid == saved->pos_id_valid && st->pos_id_raw == saved->pos_id_raw;
}
static int route_loss_same_track(const track_state_t *st){
    return route_same_track(st, &g_route_loss.state);
}
static void route_resume_tick(void){
    if(!g_route_resume.pending) return;
    track_state_t st, ready; unsigned report, toggle, after_report;
    uint32_t now = lv_tick_get();
    unsigned transport = ipc_transport_seq();
    ipc_get_state(&st);
    if(g_route_resume.gen != ipc_generation() ||
       (int32_t)(now - g_route_resume.deadline) >= 0 ||
       ui_get_source_mode() != 0 || modes_output_route() != OUT_INTERNAL ||
       cfg_get_int("spdif", 0) ||
       st.path_unavailable ||
       (st.have_track && st.player_confirmed && !st.provisional &&
        !route_same_track(&st, &g_route_resume.state))){
        route_loss_invalidate_seek(); return;
    }
    /* A diskOS resume needs an accepted Play intent and a later report. A
     * physical key has no transport epoch: require a post-recovery stopped /
     * unloaded -> playing edge, with the saved identity still loaded. */
    int evidence = ipc_resume_snapshot(&ready, &report, &toggle, &after_report);
    if(!g_route_resume.started){
        if(transport == g_route_resume.transport){
            unsigned playing_report = ipc_resume_playing_report();
            if(!evidence ||
               (int32_t)(playing_report - g_route_resume.report) <= 0 ||
               (int32_t)(playing_report - report) > 0 ||
               !ready.have_track || !ready.player_confirmed || ready.provisional ||
               ready.player_generation != g_route_resume.gen || ready.state != 0 ||
               !route_same_track(&ready, &g_route_resume.state)) return;
        } else {
            if(transport != g_route_resume.transport + 1 || toggle != transport){ route_loss_invalidate_seek(); return; }
            g_route_resume.report = after_report;
        }
        g_route_resume.started = 1;
        g_route_resume.transport = transport;
        g_route_resume.deadline = now + 10000;
        g_route_resume.probe_at = now;
    }
    if(transport != g_route_resume.transport){ route_loss_invalidate_seek(); return; }
    if(g_route_resume.sent){
        /* Enqueue is not success: require a newer position within +/- 2 s. */
        if(st.pos_seq != g_route_resume.pos_seq && st.have_track &&
           st.player_confirmed && !st.provisional && st.player_generation == g_route_resume.gen &&
           route_same_track(&st, &g_route_resume.state) &&
           labs(st.position_ms - g_route_resume.state.position_ms) <= 2000)
            route_loss_invalidate_seek();
        return;
    }
    if(modes_output_busy() || !ui_local_playback_allowed() || ui_player_settling()) return;
    if(evidence && report != g_route_resume.report &&
       ready.have_track && ready.player_confirmed && !ready.provisional &&
       ready.player_generation == g_route_resume.gen &&
       route_same_track(&ready, &g_route_resume.state) && (ready.state == 0 || ready.state == 1)){
        if(ipc_seek_if_current(g_route_resume.state.position_ms, g_route_resume.gen, ready.playback_token) == 0){
            local_seek_sent(&ready);
            g_route_resume.sent = 1; g_route_resume.pos_seq = st.pos_seq;
        }
        return;
    }
    /* Ask immediately after user intent, then at most four times per second.
     * Seek on the first usable response instead of waiting for the BT poll. */
    if((int32_t)(now - g_route_resume.probe_at) >= 0){
        ipc_send_probe("02020008"); g_route_resume.probe_at = now + 250;
    }
}
#ifdef DISKOS_TEST_BT_PREPARE
/* Experimental Bluetooth preparation: worker observations never issue commands.
 * Strict token cancellation intentionally includes uncorrelated stock stops. */
static bp_prepare g_bt_prepare;
static char g_bt_prepare_from[20];
static int bt_prepare_sleep_due(void);
static bp_input bt_prepare_input(void){
    bp_input i = {0}; unsigned screen, generation; int on;
    i.qualified = ipc_prepare_snapshot(&i.report, &i.report_serial, &i.playing_frames);
    ipc_get_state(&i.current); i.transport = ipc_transport_seq();
    ipc_screen_snapshot(&on, &screen, &i.poweroff, &generation);
    const char *expected = g_bt_prepare.route_step >= 5 ? g_bt_prepare.mac : g_bt_prepare_from;
    i.permitted = !ui_player_settling() &&
        ui_get_source_mode() == 0 && modes_output_route() == OUT_INTERNAL &&
        !modes_output_busy() && !cfg_get_int("spdif", 0) && ui_local_playback_allowed() &&
        !ui_cast_session_active() && !bt_prepare_sleep_due() &&
        (!bp_active(&g_bt_prepare) || !strcmp(g_route_mac, expected));
    return i;
}
static int bt_prepare_send(void *ctx, const char *frame, int release, unsigned report, unsigned playing){
    bp_prepare *p = ctx;
    return ipc_prepare_send(frame, p->generation, p->saved.playback_token, p->transport, report, playing, p->held, release, p->poweroff);
}
static int bt_prepare_start_probe(void *ctx, uint64_t *id){
    bp_prepare *p = ctx; return bt_prepare_probe_start(p->mac, p->generation, id);
}
static int bt_prepare_read_probe(void *ctx, uint64_t id, bc_snapshot *s, int *known, unsigned *avail){
    bp_prepare *p = ctx; return bt_prepare_probe_read(id, p->generation, s, known, avail);
}
static void bt_prepare_cancel_probe(void *ctx, uint64_t id){ (void)ctx; bt_prepare_probe_cancel(id); }
static void bt_prepare_routed(void *ctx, const char *mac){
    (void)ctx; snprintf(g_route_mac, sizeof g_route_mac, "%s", mac); modes_output_reset();
}
static const bp_sink g_bt_prepare_sink = {&g_bt_prepare, bt_prepare_send, bt_prepare_start_probe,
    bt_prepare_read_probe, bt_prepare_cancel_probe, bt_prepare_routed};
void ui_bt_route_prepare_cancel(void){
    if(bp_active(&g_bt_prepare)) fprintf(stderr, "bt prepare %llu cancelled externally phase=%d\n",
        (unsigned long long)g_bt_prepare.attempt, g_bt_prepare.phase);
    bp_cancel(&g_bt_prepare, &g_bt_prepare_sink);
}
static void bt_prepare_tick(void){
    if(!bp_active(&g_bt_prepare)) return;
    bp_input i = bt_prepare_input();
    int before = g_bt_prepare.phase;
    bp_tick(&g_bt_prepare, lv_tick_get(), &i, &g_bt_prepare_sink);
    if(before != g_bt_prepare.phase) fprintf(stderr,
        "bt prepare %llu phase=%d->%d gen=%u tx=%u token=%llu pos_seq=%u state=%d report=%u playing=%u\n",
        (unsigned long long)g_bt_prepare.attempt, before, g_bt_prepare.phase, i.current.player_generation,
        i.transport, (unsigned long long)i.current.playback_token, i.current.pos_seq,
        i.report.state, i.report_serial, i.playing_frames);
    if(g_bt_prepare.phase == BP_DONE){
        route_loss_reset(); route_state_save(g_bt_prepare.mac); g_startup_route_checked = 1;
    } else if(g_bt_prepare.phase == BP_FAILED) ui_toast("Bluetooth setup failed");
}
static int bt_prepare_route(const char *mac, int automatic){
    if(bp_active(&g_bt_prepare)){
        if(!strcmp(mac, g_bt_prepare.mac)) return 0;
        ui_bt_route_prepare_cancel();
    }
    if(!strcmp(mac, g_route_mac) && (automatic || g_bt_prepare.phase == BP_DONE)) return 0;
    ui_bt_route_prepare_cancel();
    snprintf(g_bt_prepare_from, sizeof g_bt_prepare_from, "%s", g_route_mac);
    bp_input i = bt_prepare_input();
    return bp_begin(&g_bt_prepare, lv_tick_get(), mac, cfg_get_int("bt_codec", 0), g_playing, &i);
}
/* End experimental Bluetooth preparation. */
#endif
/* A new link: the player looks for it once a second and then chooses the codec, which rebuilds the PCM. An output switch in
 * that moment opened the PCM under it, the player hung ("Device or resource busy") and its watchdog restarted the Disc
 * (V2.73, 2026-12-27). So wait for its report, or BT_READY_MS when none can come (a link from before this UI). */
#define BT_READY_MS 6000
static int bt_link_ready(const char *mac, unsigned gen){
    static char seen[20]; static unsigned seen_gen, seen_lost; static uint32_t at;
    unsigned lost = 0;
    if(ipc_bt_link_ready(mac, gen, &lost)) return 1;
    if(strcmp(seen, mac) || seen_gen != gen || seen_lost != lost){
        snprintf(seen, sizeof seen, "%s", mac); seen_gen = gen; seen_lost = lost; at = lv_tick_get();
        return 0;
    }
    return lv_tick_elaps(at) >= BT_READY_MS;
}
static int route_bt(const char *mac, int automatic){
    if(ui_cast_session_active()) return -1;             /* 16b: PREPARING..STOPPING: no route change, no codec upgrade; Bluetooth and its saved preference stay as they are, the auto-route poll retries after Cast ends */
    unsigned gen = ipc_generation();
    int loss_accepted = ui_route_bt_loss_accepted();
    if(!automatic) route_loss_invalidate_seek();
    if(ui_player_settling()) return automatic ? -1 : IPC_SEND_DEFERRED;
    if(automatic && (ui_get_source_mode() != 0 ||
                     modes_output_route() != OUT_INTERNAL ||
                     !ipc_confirmed_snapshot(NULL))) return -1;
    if(modes_output_busy()) return -1;                  /* an output switch is in flight or recovering: the auto-route poll retries */
#ifdef DISKOS_TEST_OUTPUTS
    if(modes_output_route() == OUT_USB){ ui_toast("Switch to Internal DAC first"); return -1; }
#endif
    if(!ui_local_playback_allowed()) return -1;
    if(!mac) return -1;
    char norm[20]; route_uppercase(mac, norm, sizeof norm);
    if((int)strlen(norm) != 17) return -1;             /* must be AA:BB:CC:DD:EE:FF */
    for(int i=0;i<17;i++){
        if((i+1)%3 == 0){ if(norm[i] != ':') return -1; }
        else if(!((norm[i]>='0'&&norm[i]<='9') || (norm[i]>='A'&&norm[i]<='F'))) return -1;
    }
#ifdef DISKOS_TEST_BT_PREPARE
    if(!loss_accepted && fw_os_ver() == 257 && cfg_get_int("bt_codec", 0) > 0 && cfg_get_int("bt_codec", 0) < BT_CODEC_N)
        return bt_prepare_route(norm, automatic);
#endif
    if(!loss_accepted && !strcmp(norm, g_route_mac)) return 0;   /* already routed to this device */
    if(fw_os_ver() >= 257 && !bt_link_ready(norm, gen)) return automatic ? -1 : IPC_SEND_DEFERRED;
    track_state_t st; ipc_get_state(&st);
    if(automatic && g_playing && (!st.player_confirmed || st.provisional || st.player_generation != gen)) return -1;
    int was_playing = !loss_accepted && g_playing;   /* real play state; raw st.state is unreliable (reports 0 while playing) so
                                    * the old `st.state==1` was false during playback -> pause was SKIPPED */
    if(was_playing && route_send("0201000C0000", automatic, gen) != 0) return -1;   /* pause; abort route if it can't be sent (don't switch output unpaused) */
    int fwv = fw_os_ver();
    if(fwv == 273){
        /* Stock combines BT output and Local input in mode 6 (IPC.md:116). */
        if(loss_accepted) g_route_loss.local_dirty = 1;
        if(route_send("06d5000C0006", automatic, gen) != 0) return -1;
        modes_output_reset();
    } else {
        if(route_send("0666000C0006", automatic, gen) != 0) return -1;     /* stock pre-stop: normalize local output state */
        if(route_send("0642000C0000", automatic, gen) != 0 && (automatic || loss_accepted)) return -1;                       /* reset network/output mode */
        if(route_send("0657000C0008", automatic, gen) != 0 && (automatic || loss_accepted)) return -1;                       /* work-mode 8 (required orchestration, not our work_mode) */
        if(route_send("06c1000C0000", automatic, gen) != 0 && (automatic || loss_accepted)) return -1;                       /* initialize the player's BT subsystem */
        /* A partial replacement may overwrite the accepted local output. Retain
         * its tail, but normalize local again before finishing it on failure. */
        if(loss_accepted) g_route_loss.local_dirty = 1;
        if(route_send("0666000C0002", automatic, gen) != 0) return -1;     /* out_dev = BT source */
        modes_output_reset();                               /* no longer on SPDIF / USB audio */
        if(route_send("0657000C0008", automatic, gen) != 0 && (automatic || loss_accepted)) return -1;
    }
    /* V2.57 owns connect-time codec application; V2.73 06b3 closes playback (IPC.md:94); unknown fw: never. */
    if(fwv == 209 || fwv == 228 || fwv == 240){
        char f[48];
        if(ui_bt_codec_frame(norm, f, sizeof f) != 0) return -1;
        if(route_send(f, automatic, gen) != 0) return -1;
    }
    /* V2.73 keeps one level per Bluetooth device and applies it itself: the wired level sent here would replace it. */
    if(st.volume_seq && fwv != 273){
        if(st.player_generation == gen){
            char v[16];
            snprintf(v, sizeof v, "0715000C%04X", (unsigned)st.volume);
            int rc = route_send(v, automatic, gen);
            if(rc == IPC_SEND_DEFERRED ||
               (rc != 0 && (automatic || loss_accepted))) return -1;
        } else if(automatic || loss_accepted){
            return -1;
        }
    }
    if(ipc_generation() != gen) return -1;
    /* Safe minimal resume; deterministic load/play remains a future improvement. */
    if(st.have_track && st.position_ms > 0 && (!automatic || (st.player_confirmed && !st.provisional && st.player_generation == gen))) if(route_seek(st.position_ms, automatic, gen) != 0 && (automatic || loss_accepted)) return -1;  /* resume position, not restart */
    if(was_playing && route_send("0201000C0000", automatic, gen) != 0 && (automatic || loss_accepted)) return -1;       /* play */
    snprintf(g_route_mac, sizeof g_route_mac, "%s", norm);
    route_loss_reset();
    route_state_save(norm);
    g_startup_route_checked = 1;                       /* an intentional BT route supersedes startup recovery */
    fprintf(stderr,"route BT %s (playing=%d pos=%ldms)\n", norm, was_playing, st.position_ms); fflush(stderr);
    return 0;
}
int ui_route_bt(const char *mac){ return route_bt(mac, 0); }
int ui_route_bt_automatic(const char *mac){ return route_bt(mac, 1); }
static int route_analog(int force){
    if(force < 2) route_loss_invalidate_seek();
    if(force == 3 && !ui_route_bt_loss_accepted()) route_loss_reset();
    if(modes_output_busy()) return -1;
#ifdef DISKOS_TEST_OUTPUTS
    if(modes_output_route() == OUT_USB){ ui_toast("Switch to Internal DAC first"); return -1; }
#endif
    int automatic = force;
    int lost = force >= 2;
    unsigned gen = ipc_generation();
    if(automatic && (!ipc_confirmed_snapshot(&gen) || ui_player_settling())) return -1;
    if(lost && (ui_get_source_mode() != 0 || modes_output_route() != OUT_INTERNAL ||
                cfg_get_int("spdif", 0) || !g_route_mac[0])) return -1;
    if(!ui_local_playback_allowed()) return -1;
    if(!force && !g_route_mac[0]){ route_state_remove(); return 0; }
    track_state_t st; ipc_get_state(&st);
    if(automatic && !lost && g_playing && (!st.player_confirmed || st.provisional || st.player_generation != gen)) return -1;
    /* 0666 closes and joins LOCALPLAYER; its mode-1 re-init writes state 3
     * (V2.57 0x458108..0x458198). Never toggle from inferred g_playing on loss,
     * even if position still advances into the dead sink. Keep the seek snapshot
     * across partial sends: teardown may remove the next report's track. */
    if(lost){
        if(!g_route_loss.pending || g_route_loss.gen != gen || strcmp(g_route_loss.mac, g_route_mac)){
            if(!st.player_confirmed || st.provisional || st.player_generation != gen) return -1;
            route_loss_reset();
            g_route_loss.state = st; g_route_loss.gen = gen;
            g_route_loss.transport = ipc_transport_seq();
            snprintf(g_route_loss.mac, sizeof g_route_loss.mac, "%s", g_route_mac);
            g_route_loss.pending = g_route_loss.seek_valid = 1;
        }
        if(g_route_loss.transport != ipc_transport_seq() ||
           (st.have_track && st.player_confirmed && !st.provisional && st.player_generation == gen &&
            !route_loss_same_track(&st))) g_route_loss.seek_valid = 0;
        st = g_route_loss.state;
        if(!g_route_loss.seek_valid) st.have_track = 0;
    }
    int was_playing = !lost && !ui_route_bt_loss_accepted() && g_playing;   /* loss recovery never toggles transport */
    if(was_playing && route_send("0201000C0000", automatic, gen) != 0) return -1;   /* pause; abort route if it can't be sent (don't switch output unpaused) */
    /* the route commands MUST land; if either fails, keep g_route_mac set + return failure so a
     * retry re-runs - clearing it would falsely say "on analog" and leave the player stuck on BT. */
    if(!lost || !g_route_loss.accepted || g_route_loss.local_dirty){
        if(route_send("0666000C0006", automatic, gen) != 0) return -1;  /* out_dev = analog/local DAC */
        if(lost){ g_route_loss.accepted = 1; g_route_loss.local_dirty = 0; }
    }
    if(route_send("0657000C0008", automatic, gen) != 0) return -1;
    if(!lost && st.have_track && st.position_ms > 0 && (!automatic || (st.player_confirmed && !st.provisional && st.player_generation == gen))) if(route_seek(st.position_ms, automatic, gen) != 0 && automatic) return -1;
    if(was_playing && route_send("0201000C0000", automatic, gen) != 0 && automatic) return -1;       /* play */
    if(lost){
        if(g_route_loss.seek_valid && st.have_track && st.position_ms > 0){
            memset(&g_route_resume, 0, sizeof g_route_resume);
            g_route_resume.pending = 1; g_route_resume.gen = gen;
            g_route_resume.transport = ipc_transport_seq();
            track_state_t ready; unsigned toggle, after_report;
            ipc_resume_snapshot(&ready, &g_route_resume.report, &toggle, &after_report);
            g_route_resume.state = st;
            g_route_resume.deadline = lv_tick_get() + 1800000; /* 30 minutes to user resume */
        }
        g_playing = 0;
    }
    route_loss_reset();
    g_route_mac[0] = 0;
    route_state_remove();
#ifdef DISKOS_TEST_BT_PREPARE
    ui_bt_route_prepare_cancel();
#endif
    fprintf(stderr,"route analog (playing=%d)\n", was_playing); fflush(stderr);
    return 0;
}
/* Called only after the BT poll confirms loss of the routed sink. */
int ui_route_bt_lost(int fresh){ return route_analog(fresh ? 3 : 2); }
int ui_route_analog(void){
#ifdef DISKOS_TEST_BT_PREPARE
    ui_bt_route_prepare_cancel();
#endif
    route_loss_invalidate_seek();
    if(modes_output_busy()) return -1;
    return route_analog(0);
}

/* Working-mode (audio SOURCE) switch. Replays the stock V2.28 sequences captured + live-verified
 * 2026-08-23: each sets the gadget selector byte (0642) + audio route (0657); the
 * player's state-machine thread reads the 0642 byte edge-triggered and (re)builds the USB gadget.
 * 0=Local 1=USB-DAC 2=BT-Receiving 3=USB-Storage. Pause first so the path isn't reconfigured mid-
 * output; only Local resumes (the others hand audio to the host/BT, where local playback is moot). */
/* Source intent: receiver transitions reserve UNKNOWN (-1) before output teardown.
 * Local is restored only after fresh source evidence; it remains re-issuable for recovery. */
/* _Atomic: WRITTEN on the UI thread (ui_set_source_mode) and READ on the coldplug worker thread
 * (coldplug_should_run / coldplug_thread). A plain int here is a C11 data race; the atomic makes the
 * load/store well-defined (seq_cst) without a mutex for this single word. */
static _Atomic int g_source_mode = 0;
int ui_get_source_mode(void){ return g_source_mode; }
void bt_boot_off_cancel(void);

/* SD operations share an admission gate. It closes before an export is queued and
 * reopens only after that export was observed and its return mount is confirmed. */
static int sd_exported_to_host(void);
static int coldplug_mounted(void);
static int rmguard_dir_ok(const char *dir);
static _Atomic int g_sd_writable = 1;
static _Atomic int g_sd_writers = 0;
static _Atomic int g_sd_hold = 0;
/* Player-launch verdict as the UI sees it: -1 = still pending, 0 = launched unprotected/unconfirmed,
 * 1 = this player's launch was confirmed guarded AND locally owned. Atomic because worker threads read
 * it through storage_media_local(). Admission stays CLOSED for anything but 1, which is why this is
 * separate from g_sd_hold: a PENDING verdict must not poison g_sd_phase the way a real hold does. */
static _Atomic int g_launch_verdict = -1;
static pthread_mutex_t g_sd_mode_mu = PTHREAD_MUTEX_INITIALIZER;
#define SD_EXPORT_MARKER "/tmp/.diskos_sd_export_intent"
#define SD_INSERT_PENDING "/tmp/.diskos_sd_insert_pending"
typedef enum { SD_LOCAL, SD_DRAIN, SD_WAIT_HOST, SD_HOST, SD_WAIT_LOCAL, SD_UNKNOWN } sd_phase_t;
static sd_phase_t g_sd_phase = SD_LOCAL;
static uint32_t g_sd_deadline;
static int g_sd_return_mode;
static int g_sd_reissue;
#ifdef DISKOS_TEST_OUTPUTS
static int g_sd_usb_return;
static uint32_t g_sd_usb_reset_at;
static unsigned g_sd_usb_gen;
#define SD_USB_SETTLE_MS 1500u
#endif
static void storage_tick(lv_timer_t *t);
static int storage_media_local(void);
static int storage_host_confirmed(void);
static int source_sd_allowed(void){
    return atomic_load(&g_launch_verdict) == 1 && g_sd_phase == SD_LOCAL && !g_sd_hold && sd_io_healthy();
}

/* Close both SD admission gates. storage_tick cannot resume them while a power path holds them. */
static _Atomic int g_sd_quiesce = 0;
int ui_local_playback_allowed(void){
    ipc_source_evidence e; ipc_source_snapshot(&e);
    return !g_sd_quiesce && source_sd_allowed() && g_source_mode == 0 &&
        !(receiver_available() && e.valid && e.mode == 10);
}

/* RECEIVER-ENTRY-BEGIN: main-thread owner; SD access remains independent. */
static struct { int owned, active, failed, step, paused; receiver_source target;
    unsigned gen; uint32_t started; ho_drain drain;
    uint64_t sent_sequence; } g_rxsw;

int ui_receiver_exit_needs_confirm(void){
    ipc_source_evidence e;
    ipc_source_snapshot(&e);
    if(!receiver_available()) return 0;
    if(e.valid && e.mode == 10) return 1;
    if(!g_rxsw.owned || g_rxsw.target != RECEIVER_SOURCE_AIRPLAY ||
       g_rxsw.step < (fw_receiver_one_step() ? 1 : 2)) return 0;   /* the source frame is out */
    /* A queued AirPlay start remains possible until fresh evidence says
     * otherwise. Pending/failed UI state alone proves no departure. */
    return !e.valid || e.mode < 0 ||
        (e.generation == g_rxsw.gen &&
         e.sequence <= g_rxsw.sent_sequence);
}

static int play_recent(void);
/* V2.73 receiver entry/return: the Audio Source 06d5 send and ack accounting (defined with wm_*). */
static int receiver_wm_send(int w, unsigned gen);
static int receiver_wm_acked(int w, unsigned gen);
static void receiver_wm_done(void);
static const char *receiver_blocked(receiver_source target){
    unsigned gen;
    if(!receiver_available()) return N_("Not available on this firmware");
    if(target == RECEIVER_SOURCE_AIRPLAY){   /* a Cast session or a waiting picker request (ui_cast_phase != 0) blocks reception */
        if(ui_cast_phase() != 0) return N_("Stop beaming to change this");
        const char *busy = receiver_entry_blocked_reason();
        if(busy) return busy;
    }
    if(!ipc_confirmed_snapshot(&gen) || ui_player_settling()) return N_("Player is starting - try again");
    if(!source_sd_allowed() || g_sd_quiesce) return N_("SD card is not ready");
    if(power_shutdown_phase() != PW_OFF) return N_("Shutting down");
    if(modes_output_busy() || play_recent()) return N_("Player is busy - try again");
    int actual = ui_detect_source_mode(); /* USB can survive a UI-only restart. */
    if(g_source_mode == 1 || g_source_mode == 3 || actual == 1 || actual == 3) return N_("Return to Local first");
    if(g_route_mac[0] || modes_output_route() != OUT_INTERNAL ||
       (fw_receiver_one_step() && ipc_output_bt() == 1)) return N_("Switch to Internal DAC first");
    if(target == RECEIVER_SOURCE_AIRPLAY && wifi_connectivity() != 1) return N_("Connect to Wi-Fi first (Settings > Network)");
    return NULL;
}
/* Theme changes re-exec the UI, and a fresh process cannot prove an idle AirPlay session is still selected, so they
 * are refused in every non-Local receiver state: owned, switching, returning, uncertain/failed, or AirPlay observed
 * (selected mirror or the wire mode, which also survives a UI-only restart). */
static int receiver_theme_blocked(void){
    ipc_source_evidence e; ipc_source_snapshot(&e);
    return g_rxsw.owned || g_rxsw.active || g_rxsw.failed || g_source_mode == SOURCE_AIRPLAY ||
        (receiver_available() && e.valid && e.mode == 10);
}
int ui_receiver_in_use(void){ return receiver_theme_blocked(); }
static void receiver_recover(void){
    receiver_uncertain(); g_rxsw.active = 0; g_rxsw.failed = 1;
    /* Ownership stays held until an explicit Local reconciliation succeeds. */
    ui_toast("Player state uncertain - Return to Local");
}
static int receiver_switch(receiver_source target){
    if(g_rxsw.active){ ui_toast("Switching..."); return -1; }
    if(g_rxsw.owned && target != RECEIVER_SOURCE_LOCAL){ ui_toast("Return to Local first"); return -1; }
    if(fw_receiver_one_step() && ui_source_switch_pending()){ ui_toast("Switching..."); return -1; }   /* an Audio Source 06d5 is waiting for its ack */
    const char *why = receiver_blocked(target);
    if(why){ ui_toast(why); return -1; }
    if(!receiver_expect(target)) return -1;
    if(fw_receiver_one_step()) receiver_wm_done();   /* a timed-out Audio Source request may not publish its source any more; its ack stays counted */
    bt_boot_off_cancel();
    receiver_snapshot r; receiver_get_snapshot(&r);
    g_rxsw.owned = g_rxsw.active = 1; g_rxsw.failed = g_rxsw.step = 0;
    g_rxsw.target = target; g_rxsw.gen = r.generation;
    g_rxsw.started = lv_tick_get(); memset(&g_rxsw.drain, 0, sizeof g_rxsw.drain); g_rxsw.paused = 0;
    g_source_mode = -1; /* no Local selection while the output may be torn down */
    ui_toast(target == RECEIVER_SOURCE_AIRPLAY ? "Starting AirPlay..." : "Returning to Local...");
    return 0;
}
static int receiver_local_teardown(void *ctx){ (void)ctx; return modes_local_teardown(g_rxsw.gen); }
static void receiver_entry_tick(void){
    receiver_observe(!g_rxsw.owned);
    receiver_snapshot r; receiver_get_snapshot(&r);
    if(!g_rxsw.owned){
        /* Adoption (fresh UI, player restart): the controller observed an already selected AirPlay source. Take
         * ownership and the source mode as they are: no entry transaction, no frame of any kind. */
        if(r.phase == RECEIVER_SELECTED && r.source == RECEIVER_SOURCE_AIRPLAY){
            g_rxsw.owned = 1; g_rxsw.active = g_rxsw.failed = g_rxsw.paused = 0;
            g_rxsw.target = RECEIVER_SOURCE_AIRPLAY; g_rxsw.step = 2; g_rxsw.gen = r.generation;
            g_source_mode = SOURCE_AIRPLAY;
        }
        return;
    }
    if(!g_rxsw.active){
        if(!g_rxsw.failed && r.phase != RECEIVER_SELECTED) receiver_recover();
        return;
    }
    if(lv_tick_elaps(g_rxsw.started) >= 6000 || r.generation != g_rxsw.gen ||
       r.phase == RECEIVER_UNCERTAIN){ receiver_recover(); return; }
    int one_step = fw_receiver_one_step();
    int wv = g_rxsw.target == RECEIVER_SOURCE_AIRPLAY ? 5 : 0;   /* 06d5 work mode: 5 AirPlay, 0 Local */
    int count = one_step ? 1 : g_rxsw.target == RECEIVER_SOURCE_AIRPLAY ? 2 : 3;
    if(g_rxsw.step == count){
        /* One step: the a6d5 ack is needed, and ipc.c takes it as the source report too (a607 comes only on a change). */
        if(r.phase == RECEIVER_SELECTED && r.source == g_rxsw.target &&
           (!one_step || receiver_wm_acked(wv, g_rxsw.gen))){
            if(one_step) receiver_wm_done();
            g_rxsw.active = 0;
            if(r.source == RECEIVER_SOURCE_LOCAL){
                g_source_mode = 0; g_playing = 0; g_rxsw.owned = 0;
            } else g_source_mode = SOURCE_AIRPLAY;
        }
        return;
    }
    if(r.phase == RECEIVER_PENDING_ARM) return; /* RX owns the drain barrier */
    if(r.phase != RECEIVER_PENDING){ receiver_recover(); return; }
    const char *why = receiver_blocked(g_rxsw.target);
    if(why){ receiver_recover(); return; }
    /* Local teardown needs proven silence. Stock receiver exit tears reception
     * down directly: never send a transport toggle on Return to Local. */
    if(g_rxsw.target == RECEIVER_SOURCE_AIRPLAY){
        if(!g_rxsw.paused){
            if(ui_is_playing() && ipc_send_automatic("0201000C0000", r.generation) != 0) return;
            g_rxsw.paused = 1;
        }
        int drained = ho_drain_step(&g_rxsw.drain, lv_tick_get(), ui_is_playing(),
                                    modes_receiver_quiet(), receiver_local_teardown, NULL);
        if(drained < 0){ receiver_recover(); return; }
        if(!drained) return;
    }
    if(one_step){
        ipc_source_evidence before;
        ipc_source_snapshot(&before);
        int rc = receiver_wm_send(wv, r.generation);
        if(rc == IPC_SEND_DEFERRED) return;
        if(rc != 0){ receiver_recover(); return; }
        if(g_rxsw.target == RECEIVER_SOURCE_AIRPLAY) g_rxsw.sent_sequence = before.sequence;
        g_rxsw.step = 1;
        return;
    }
    static const char *entry[] = { "0666000C0006", "0657000C000A" };
    static const char *local[] = { "0666000C0006", "0642000C0000", "0657000C0008" };
    while(g_rxsw.step < count){
        if(receiver_blocked(g_rxsw.target)){ receiver_recover(); return; }
        ipc_source_evidence before;
        ipc_source_snapshot(&before);
        int rc = ipc_send_automatic((g_rxsw.target == RECEIVER_SOURCE_AIRPLAY ? entry : local)[g_rxsw.step], r.generation);
        if(rc == IPC_SEND_DEFERRED) return;
        if(rc != 0){ receiver_recover(); return; }
        if(g_rxsw.target == RECEIVER_SOURCE_AIRPLAY && g_rxsw.step == 1)
            g_rxsw.sent_sequence = before.sequence;
        g_rxsw.step++;
    }
}
/* Sleep timer elapsed while a receiver holds the source (owner decision 10: EXIT). Every state counts - playing, paused,
 * waiting for a sender, switching or recovering - because the receiver session is what keeps the Disc awake and the timer
 * means "stop for the night"; the sender's play state is irrelevant and no remote pause is sent. This is Return to Local's
 * own switch (the receiver menu reaches it through its exit gate after a "Confirm exit?" prompt; an unattended expiry
 * has nobody to answer it): no transport frame, no local start, Local stays paused. The caller keeps the timer armed and
 * stops asking once the receiver is gone. A refused or failed return is retried every RX_SLEEP_FAST_MS for the first
 * RX_SLEEP_FAST_TRIES attempts, then every RX_SLEEP_SLOW_MS; the timer is never disarmed while a receiver is in use. */
#define RX_SLEEP_FAST_TRIES 5
#define RX_SLEEP_FAST_MS 2000u
#define RX_SLEEP_SLOW_MS 15000u
static void receiver_sleep_exit(uint32_t armed_at){
    static uint32_t key, next; static int keyed, tries, waiting;
    uint32_t t = lv_tick_get();
    if(!keyed || key != armed_at){ keyed = 1; key = armed_at; tries = 0; waiting = 0; }
    if(g_rxsw.active) return;                                     /* a switch is already running: let it finish */
    if(waiting && (int32_t)(t - next) < 0) return;
    next = t + (++tries <= RX_SLEEP_FAST_TRIES ? RX_SLEEP_FAST_MS : RX_SLEEP_SLOW_MS); waiting = 1;
    (void)receiver_switch(RECEIVER_SOURCE_LOCAL);
}
/* TODO slice 9b2: an unknown source at startup must block Local starts (needs the Disc source query qualified first). */
/* RECEIVER-ENTRY-END */

void ui_sd_quiesce_begin(void){
    if(atomic_fetch_add(&g_sd_quiesce, 1) != 0) return;   /* each owner releases only its own hold */
    sd_io_hold();
    atomic_store(&g_sd_writable, 0);
    custom_picker_dark();
}
int ui_sd_quiesce_drained(void){ return !aps_sender_active(&g_sender) && !g_sender_pending && sd_io_active() == 0 && atomic_load(&g_sd_writers) == 0; }
void ui_sd_quiesce_end(void){
    if(atomic_fetch_sub(&g_sd_quiesce, 1) != 1) return;   /* another owner still holds the card closed */
    if(g_sd_phase == SD_LOCAL && !g_sd_hold){ atomic_store(&g_sd_writable, 1); sd_io_resume(); ui_library_check(); }
}
int sd_write_begin(void){
    atomic_fetch_add(&g_sd_writers, 1);
    if(!atomic_load(&g_sd_writable) || !storage_media_local()){
        atomic_fetch_sub(&g_sd_writers, 1); return 0;
    }
    return 1;
}
void sd_write_end(void){ atomic_fetch_sub(&g_sd_writers, 1); }
/* V2.73 06d5 wait: see wm_prepare / wm_tick */
static struct { int want, mode, resume, active, failed, sent_ok, last; unsigned gen, need, sent[7], sent_gen, spdif_seq; uint32_t deadline; } g_wm;
int ui_source_switch_failed(void){ return g_sd_phase == SD_UNKNOWN || g_sd_hold || g_rxsw.failed || g_wm.failed; }
int ui_source_switch_pending(void){
    return g_rxsw.active || g_wm.active || g_sd_phase == SD_DRAIN || g_sd_phase == SD_WAIT_HOST || g_sd_phase == SD_WAIT_LOCAL;
}
/* State is recorded BEFORE sending a request, so a UI restart cannot forget a
 * queued export. E/H/R distinguish an unobserved export from a confirmed one. */
static int storage_mark(char phase, int mode){
    char tmp[] = SD_EXPORT_MARKER ".XXXXXX";
    int fd = mkstemp(tmp); if(fd < 0) return 0;
    char b[8]; int n = snprintf(b, sizeof b, "%c %d\n", phase, mode);
    int ok = write(fd, b, (size_t)n) == n && fsync(fd) == 0;
    if(close(fd) != 0) ok = 0;
    if(!ok || rename(tmp, SD_EXPORT_MARKER) != 0){ unlink(tmp); return 0; }
    return 1;
}
/* Verifying our own PATH is not enough: the already-running stock player can
 * have inherited an unprotected environment from an older boot image. */
static int storage_player_guarded(void){
    DIR *d = opendir("/proc"); if(!d) return 0;
    struct dirent *e; int found = 0, ok = 1;
    while(ok && (e = readdir(d))){
        if(e->d_name[0] < '0' || e->d_name[0] > '9') continue;
        char p[320], comm[64]; snprintf(p, sizeof p, "/proc/%s/comm", e->d_name);
        FILE *f = fopen(p, "r"); if(!f) continue;
        char *got = fgets(comm, sizeof comm, f); fclose(f);
        if(!got || strcmp(comm, "mq_player\n")) continue;
        found++;
        snprintf(p, sizeof p, "/proc/%s/environ", e->d_name);
        f = fopen(p, "r"); if(!f){ ok = 0; break; }
        char env[8192]; size_t n = fread(env, 1, sizeof env - 1, f);
        int err = ferror(f); fclose(f); env[n] = 0;
        if(err || n == sizeof env - 1){ ok = 0; break; }
        int guarded = 0;
        for(size_t i = 0; i < n; i += strlen(env + i) + 1){
            if(strncmp(env + i, "PATH=", 5)) continue;
            char *path = env + i + 5, *sep = strchr(path, ':');
            if(sep) *sep = 0;
            guarded = path[0] == '/' && rmguard_dir_ok(path);
            break;
        }
        if(!guarded) ok = 0;
    }
    closedir(d);
    return found > 0 && ok;
}
/* V2.73: one stock 06d5 work-mode command per source change (IPC.md:116, P273@0x5342b8; table P273@0x72d318). It runs
 * the 0666 6 pre-stop, the 0642 core and 0657 itself, so no legacy frame is sent. Values: 0 Local, 1 UAC, 3 BT sink,
 * 4 USB storage (0642 1 + 0657 8); the player acks with a6d5 <value> (UAC: only once a USB host is ready). */
static int source_wm_value(int mode){
    static const signed char t[4] = { 0, 1, 3, 4 };
    return mode >= 0 && mode < 4 ? t[mode] : -1;
}
/* Each accepted request starts clean: no wait, no old failure. */
static void wm_clear(void){ g_wm.active = g_wm.failed = g_wm.resume = 0; g_wm.want = -1; }
/* Never forgive a missing reply. Count even the untracked Storage return.
 * A later request with debt needs all replies or independent source evidence. */
static int wm_prepare(int w, unsigned gen){
    unsigned n;
    if(w == 3 && (access("/tmp/bt_disabling", F_OK) == 0 || access("/tmp/bt_enabling", F_OK) == 0)) return 0;
    if(!ipc_workmode_replies(w, gen, &n)) return 0;
    if(g_wm.failed && g_wm.gen == gen && g_wm.want == w && n < g_wm.need){
        if(w == 0) ipc_send_cmd_for_generation("02020008", gen);
        return 0;
    }
    if(!g_wm.sent_ok || g_wm.sent_gen != gen) memset(g_wm.sent, 0, sizeof g_wm.sent);
    if(g_wm.sent[w] < n) g_wm.sent[w] = n;
    return 1;
}
static void wm_sent(int w, unsigned gen){
    wm_clear();
    g_wm.sent_ok = 1; g_wm.sent_gen = gen; g_wm.last = w;
    if(w == 1 || w == 4) return;   /* gadget owns settlement */
    g_wm.want = w; g_wm.gen = gen; g_wm.need = ++g_wm.sent[w];
}
/* The player reported SPDIF on/off after a source change (V2.73 a824): mirror it, never a guess. */
static void wm_spdif(void){
    unsigned gen, seq;
    int v = g_wm.sent_ok ? ipc_spdif_report(&gen, &seq) : -1;
    if(v < 0 || seq == g_wm.spdif_seq || gen != g_wm.sent_gen || modes_output_busy()) return;
    modes_output_observe(v, gen);
    g_wm.spdif_seq = seq;
}
static void wm_fail(void){
    g_wm.active = 0; g_wm.failed = 1; g_wm.resume = 0; g_source_mode = -1;   /* no Local selection on an unconfirmed switch */
    ui_toast("Couldn't switch mode");
}
/* Only a timely acknowledgement may resume playback. A fresh mode
 * observation can recover the selection after failure, never pay down debt. */
static void wm_tick(void){
    wm_spdif();
    if(g_wm.want < 0 || (!g_wm.active && !g_wm.failed)) return;
    unsigned n = 0;
    int state = ipc_workmode_replies(g_wm.want, g_wm.gen, &n);
    if(!state){
        if(g_wm.active) wm_fail();
        g_wm.want = -1;
        return;
    }
    int expired = g_wm.failed || (int32_t)(lv_tick_get() - g_wm.deadline) >= 0;
    if(expired) g_wm.resume = 0;
    if(n < g_wm.need && !(expired && state == 2)){
        if(expired && g_wm.active){
            wm_fail();
            if(g_wm.want == 0) ipc_send_cmd_for_generation("02020008", g_wm.gen);
        }
        return;
    }
    if(g_source_mode == -1) g_source_mode = g_wm.mode;
    if(g_wm.mode == 0 && g_wm.resume){
        unsigned gen, seq;
        if(ipc_spdif_report(&gen, &seq) == 0 && gen == g_wm.gen && seq == g_wm.spdif_seq)
            ipc_send_cmd_for_generation("0201000C0000", gen);
    }
    wm_clear();
}
static int source_send(int mode){
    int v = fw_os_ver();
#ifdef DISKOS_TEST_OUTPUTS
    if(mode < 0 || mode > 3) return -1;
#endif
    if(!fw_source_switchable()) return -1;
    if(v == 273){
        int w = source_wm_value(mode);
        unsigned gen;
        char f[16];
        if(w < 0 || !ipc_confirmed_snapshot(&gen)) return -1;
        if(mode != 0 && g_route_mac[0]) return -1;
        if(!wm_prepare(w, gen)) return -1;
        route_loss_invalidate_seek();
        snprintf(f, sizeof f, "06d5000C%04X", (unsigned)w & 0xFFFFu);
        if(ipc_send_cmd_for_generation(f, gen) != 0) return -1;
        if(mode != 0) bt_boot_off_cancel();
        wm_sent(w, gen);
        if(g_route_mac[0]){ route_loss_reset(); g_route_mac[0] = 0; route_state_remove(); }   /* the headphone route is gone */
        return 0;   /* output mirrors follow the player's a824 (wm_spdif), not an assumed internal route */
    }
    if(mode != 0) bt_boot_off_cancel();
    route_loss_invalidate_seek();
    if(ipc_send_cmd("0666000C0006") < 0) return -1;
    modes_output_reset();                                /* every source change starts from the internal DAC route */
    switch(mode){
        case 0:
            usleep(100000);                              /* stock route-to-gadget settle */
            if(ipc_send_cmd("0642000C0000") < 0) return -1;
            return ipc_send_cmd("0657000C0008");           /* LOCALPLAYER */
        case 1:
            usleep(100000);                              /* V209/V228/V240/V257 stock sequence */
            if(ipc_send_cmd("0642000C0002") < 0) return -1;
            return ipc_send_cmd("0657000C0001");           /* UAC */
        case 2:
            if(ipc_send_cmd("0818000C0000") < 0 || ipc_send_cmd("0642000C0000") < 0) return -1;
            return ipc_send_cmd("0657000C0006");
        case 3:
            if(ipc_send_cmd("0642000C0001") < 0) return -1;
            return ipc_send_cmd("0657000C0008");
    }
    return -1;
}
/* The receiver's 06d5 (V2.73): same frame, debt check and ack count as source_send, but no g_wm wait state: the receiver
 * tick owns the wait and also needs the source report. Returns 0 sent, IPC_SEND_DEFERRED to retry, else -1/refused. */
static int g_rx_wm_owed;   /* the request just sent follows a lost ack of an earlier 06d5 with the same value */
static int receiver_wm_send(int w, unsigned gen){
    char f[16];
    unsigned n = 0;
    if(!wm_prepare(w, gen) || !ipc_workmode_replies(w, gen, &n)) return -1;
    route_loss_invalidate_seek();
    snprintf(f, sizeof f, "06d5000C%04X", (unsigned)w & 0xFFFFu);
    /* A repeat of the last 06d5 (Return to Local after a lost ack): replies come in request order and either one means the same
     * source, so the next ack settles it. After any other value an old ack proves nothing: every reply is needed. */
    unsigned need = g_wm.sent_ok && g_wm.sent_gen == gen && g_wm.last == w ? n + 1 : g_wm.sent[w] + 1;
    ipc_workmode_expect(w, gen, need);
    int rc = ipc_send_automatic(f, gen);
    if(rc == 0){ g_rx_wm_owed = g_wm.sent[w] > n; wm_sent(w, gen); g_wm.need = need; }
    return rc;
}
/* Acked, or (only when an earlier ack was lost) the player's mode report that arrived after THIS send: ipc.c state 2.
 * Without that debt the ack stays required; an old late ack never reaches need, so it cannot stand in for this one. */
static int receiver_wm_acked(int w, unsigned gen){
    unsigned n = 0;
    if(g_wm.want != w || g_wm.gen != gen) return 0;
    int st = ipc_workmode_replies(w, gen, &n);
    return st && (n >= g_wm.need || (st == 2 && g_rx_wm_owed));
}
static void receiver_wm_done(void){ wm_clear(); }
static int source_send_tracked(int mode){
    if(source_send(mode) < 0) return -1;
    if(fw_os_ver() == 273 && g_wm.want >= 0){ g_wm.active = 1; g_wm.mode = mode; g_wm.deadline = lv_tick_get() + 5000; }
    return 0;
}
static void storage_unknown(const char *why){
    sd_io_hold(); atomic_store(&g_sd_writable, 0); g_sd_phase = SD_UNKNOWN;
    fprintf(stderr, "storage: %s; SD access remains held\n", why); fflush(stderr);
    ui_toast("Storage state uncertain - reboot device");
}
int ui_set_source_mode(int mode){
    route_loss_invalidate_seek();
    if(modes_output_busy()){ ui_toast("Switching output - try again"); return -1; }
#ifdef DISKOS_TEST_OUTPUTS
    if(modes_output_route() == OUT_USB && ((mode >= 0 && mode <= 3) || mode == SOURCE_AIRPLAY))
        return modes_usb_leave(mode);
#endif
    if(mode == SOURCE_AIRPLAY) return receiver_switch(RECEIVER_SOURCE_AIRPLAY);
    ipc_source_evidence e; ipc_source_snapshot(&e);
    if(g_rxsw.owned || (receiver_available() && e.valid && e.mode == 10)){
        if(mode == 0) return receiver_switch(RECEIVER_SOURCE_LOCAL);
        ui_toast("Return to Local first"); return -1;
    }
    if(mode < 0 || mode > 3) return -1;
    if(atomic_load(&g_sd_quiesce)) return -1;
    if(!fw_source_switchable()){
        ui_toast("Source switching unavailable on this firmware"); return -1;
    }
    if(ui_source_switch_pending()){ ui_toast("Storage is switching"); return -1; }
    if(g_sd_phase == SD_UNKNOWN || g_sd_hold || !sd_io_healthy()){ ui_toast("SD access is held this boot"); return -1; }
    /* Every source change drives the player (and USB/card ownership with it), so none may happen before this
     * boot's launch verdict has qualified the player - a PENDING or negative verdict refuses it too. */
    if(atomic_load(&g_launch_verdict) != 1){ ui_toast("SD access is not ready yet"); return -1; }
    if(fw_os_ver() == 273){
        if(mode && (g_route_mac[0] || ipc_output_bt() == 1)){
            ui_toast("Bluetooth output is active"); return -1;
        }
        unsigned gen;
        if(!ipc_confirmed_snapshot(&gen) || !wm_prepare(source_wm_value(mode), gen)){
            ui_toast("Player is busy - try again"); return -1;
        }
    }
    if(mode == 3){
        if(g_sd_phase == SD_HOST) return 0;
        if(scanner_active()){ ui_toast("Let the library scan finish first"); return -1; }
        if(!storage_player_guarded()){ ui_toast("Storage protection is unavailable"); return -1; }
        if(!storage_media_local()){ ui_toast("SD card is not ready"); return -1; }
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 200000000L; if(ts.tv_nsec >= 1000000000L){ ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        if(pthread_mutex_timedlock(&g_sd_mode_mu, &ts) != 0){ ui_toast("SD card is busy - try again"); return -1; }
        if(!storage_mark('D', 3)){ pthread_mutex_unlock(&g_sd_mode_mu); ui_toast("Couldn't prepare USB storage"); return -1; }
        bt_boot_off_cancel();
        wm_clear();
        sd_io_hold(); atomic_store(&g_sd_writable, 0); g_source_mode = 3;
        g_sd_phase = SD_DRAIN; g_sd_deadline = lv_tick_get() + 20000;
        art_cancel();
        pthread_mutex_unlock(&g_sd_mode_mu);
        return 0;
    }
    if(g_sd_phase == SD_HOST){
        if(!storage_mark('R', mode)){ ui_toast("Couldn't leave USB storage"); return -1; }
        g_sd_return_mode = mode; g_sd_phase = SD_WAIT_LOCAL;
        g_sd_deadline = lv_tick_get() + 20000;
        wm_clear();
        if(source_send(mode) < 0){ storage_unknown("return request failed"); return -1; }
        return 0;
    }
    int was_playing = g_playing && (fw_os_ver() != 273 || g_source_mode == 0);
    if(was_playing && ipc_send_cmd("0201000C0000") < 0){ ui_toast("Player is busy - try again"); return -1; }
    if(fw_os_ver() == 273 && (g_route_mac[0] || ipc_output_bt() == 1)) was_playing = 0;
    if(source_send_tracked(mode) < 0){ ui_toast("Couldn't switch mode"); return -1; }
    if(g_wm.active){   /* V2.73: the source is published (and Local resumed) by wm_tick once the player acks */
        g_wm.resume = mode == 0 && was_playing; g_source_mode = -1;
        return 0;
    }
    g_source_mode = mode;
    if(mode == 0 && was_playing) ipc_send_cmd("0201000C0000");
    return 0;
}
static void storage_resume_local(void){
    if(unlink(SD_EXPORT_MARKER) != 0 && errno != ENOENT){ storage_unknown("cannot clear handoff state"); return; }
    if(!sd_io_resume()){ storage_unknown("local mount changed during return"); return; }
    atomic_store(&g_sd_writable, 1); g_sd_phase = SD_LOCAL; g_source_mode = g_sd_return_mode;
    g_sd_reissue = 0;
#ifdef DISKOS_TEST_OUTPUTS
    g_sd_usb_return = 0;
#endif
    ui_library_check();
    albumwall_prewarm_seed();
    fprintf(stderr, "storage: local mount confirmed; SD readers and artwork cache resumed\n"); fflush(stderr);
}
static void storage_tick(lv_timer_t *t){
    (void)t;
    if(g_sd_hold || atomic_load(&g_sd_quiesce)) return;   /* a Restart is draining the card: never reopen it here */
    if(!sd_io_healthy()){
        if(g_sd_phase != SD_UNKNOWN) storage_unknown("artwork decoder did not exit");
        return;
    }
    if(g_sd_phase == SD_LOCAL){
        if(!sd_io_allowed() && storage_media_local()){
            if(sd_io_resume() && mdb_total_song_count() == 0 && !mdb_load_failed()) scanner_start();
        }
        return;
    }
    if(g_sd_phase == SD_DRAIN){
        if(sd_io_active() == 0 && atomic_load(&g_sd_writers) == 0){
            if(!storage_mark('E', 3)){ storage_unknown("cannot record export request"); return; }
            g_sd_phase = SD_WAIT_HOST; g_sd_deadline = lv_tick_get() + 20000;
            if(g_playing && ipc_send_cmd("0201000C0000") < 0){ storage_unknown("pause request failed"); return; }
            if(source_send(3) < 0) storage_unknown("export request failed");
            return;
        }
        if((int32_t)(lv_tick_get() - g_sd_deadline) >= 0){
            /* No export command was sent. Existing readers must finish before the
             * gate can reopen; never claim a transfer occurred. */
            storage_unknown("SD readers did not finish");
        }
    } else if(g_sd_phase == SD_WAIT_HOST){
        if(storage_host_confirmed() && !coldplug_mounted()){
            if(!storage_mark('H', 3)){ storage_unknown("cannot record completed export"); return; }
            g_sd_phase = SD_HOST;
            g_sd_reissue = 0;
            fprintf(stderr, "storage: export confirmed with no local mount\n"); fflush(stderr);
        } else if((int32_t)(lv_tick_get() - g_sd_deadline) >= 0) storage_unknown("export not confirmed");
        /* A recovered E/R marker must not drive the player before this launch is qualified: the reissue
         * is a storage TRANSITION, so it belongs behind the same gate as every other card access. */
        else if(g_sd_reissue && atomic_load(&g_launch_verdict) == 1 && source_send(3) == 0) g_sd_reissue = 0;
    } else if(g_sd_phase == SD_WAIT_LOCAL){
#ifdef DISKOS_TEST_OUTPUTS
        /* A legacy R 4 marker returns to Local on one confirmed peer. */
        if(g_sd_usb_return){
            static int expired;
            unsigned gen;
            if(!expired && (int32_t)(lv_tick_get() - g_sd_deadline) >= 0){
                expired = 1;
                ui_toast("Storage state uncertain - reboot device");
            }
            if(atomic_load(&g_launch_verdict) != 1) return;
            if(!ipc_confirmed_snapshot(&gen) || !ipc_usb_peer_confirmed(gen) || ui_player_settling()){
                g_sd_reissue = 1;
                g_sd_usb_reset_at = lv_tick_get();
                return;
            }
            if(gen != g_sd_usb_gen){
                g_sd_usb_gen = gen;
                g_sd_reissue = 1;
                g_sd_usb_reset_at = lv_tick_get();
            }
            if(lv_tick_elaps(g_sd_usb_reset_at) < SD_USB_SETTLE_MS) return;
            if(!g_sd_reissue && modes_usb_device_role(gen)){
                if(expired) storage_unknown("USB return exceeded Storage deadline");
                else if(storage_media_local() && ipc_usb_peer_confirmed(gen)) storage_resume_local();
                return;
            }
            int v = fw_os_ver();
            if(v != 209 && v != 228 && v != 240 && v != 257) return;   /* V2.73 held: see fwcaps.c */
            g_sd_reissue = 1;
            if(ui_usb_gadget_bound() == 0 && !ui_is_playing() && modes_receiver_quiet()){
                if(modes_usb_local_reset(gen) == 0) g_sd_reissue = 0;
                g_sd_usb_reset_at = lv_tick_get();
            }
            return;
        }
#endif
        if(storage_media_local()){ storage_resume_local(); return; }
        if((int32_t)(lv_tick_get() - g_sd_deadline) >= 0) storage_unknown("return mount not confirmed");
        /* same gate as the recovered export above: a recovered R marker must not drive the player before
         * this launch is qualified */
        else if(g_sd_reissue && atomic_load(&g_launch_verdict) == 1 && source_send(g_sd_return_mode) == 0)
            g_sd_reissue = 0;
    }
}
static void storage_init(void){
    sd_io_init(storage_media_local);
    FILE *f = fopen(SD_EXPORT_MARKER, "r");
    if(f){
        char phase = 0; int mode = 0;
        int n = fscanf(f, "%c %d", &phase, &mode); fclose(f);
        atomic_store(&g_sd_writable, 0);
        if(n == 2 && (phase == 'H' || phase == 'E') && storage_host_confirmed() && !coldplug_mounted()){
            g_sd_phase = storage_mark('H', 3) ? SD_HOST : SD_UNKNOWN; g_source_mode = 3;
        } else if(n == 2 && phase == 'E' && mode == 3){
            g_sd_phase = SD_WAIT_HOST; g_source_mode = 3; g_sd_reissue = 1;
            g_sd_deadline = lv_tick_get() + 20000;
        } else if(n == 2 && phase == 'R' && mode >= 0 && mode < 3){
            g_sd_phase = SD_WAIT_LOCAL; g_sd_return_mode = mode; g_source_mode = 3; g_sd_reissue = 1;
            g_sd_deadline = lv_tick_get() + 20000;
#ifdef DISKOS_TEST_OUTPUTS
        } else if(n == 2 && phase == 'R' && mode == 4){
            g_sd_phase = SD_WAIT_LOCAL; g_sd_return_mode = 0; g_source_mode = 3; g_sd_reissue = 1;
            g_sd_usb_return = 1;
            g_sd_deadline = lv_tick_get() + 20000;
#endif
        } else if(n == 2 && phase == 'D' && !sd_exported_to_host()){
            /* D is always replaced by E before any export command is sent. */
            if(unlink(SD_EXPORT_MARKER) == 0){ g_sd_phase = SD_LOCAL; atomic_store(&g_sd_writable, 1); }
            else g_sd_phase = SD_UNKNOWN;
        } else g_sd_phase = SD_UNKNOWN;
    } else if(errno != ENOENT || sd_exported_to_host()){
        g_sd_phase = SD_UNKNOWN; atomic_store(&g_sd_writable, 0);
    }
    if(sd_close_hold_present()){
        g_sd_hold = 1;
        ipc_sd_close_hold(1);
    }
    if(g_sd_hold){ g_sd_phase = SD_UNKNOWN; atomic_store(&g_sd_writable, 0); }
    if(g_sd_phase == SD_LOCAL && !g_sd_hold) sd_io_resume();
}

static int book_session_active(void);   /* fwd: an audiobook is the active playback context (defined with the book statics) */

/* The play mode the player was last SENT successfully (0..4), -1 = unknown (player reconnect until the re-send, a
 * failed send), -2 = nothing sent yet by THIS UI process. cfg work_mode is the user's PREFERRED mode; this is the
 * applied one, which Up Next needs to pick the right order. User 0102 sends go through send_play_mode;
 * reconnect replay records its automatic enqueue below. */
static int g_mode_applied = -2;
/* Cast slice 14a: while the Cast facade owns playback (playback_source() != LOCAL) no library selection may start the Disc's
 * own audio on top of the receiver. Every public start path below checks this FIRST - before any DB or reserved-slot write
 * and before any /player frame (0100 / 0102 / 0657 / 0666 via modes_local_init) - and fails closed with a toast. This is a
 * refusal only: slices 14b-14g replace it with Cast queue behaviour. NOT folded into ui_local_playback_allowed(): the handoff
 * machine uses that as its sd_ok input (ho_tick), and tearing the session down on a guard change would be wrong. */
static ho g_ho;   /* the Cast handoff machine (wired below); declared here so the guard can read its state */
/* Also true while the handoff is pausing the Disc or casting (slice 14e1, 14a carry-over): the facade is CAST only from the media edge on. */
int ui_cast_session_active(void){ return ho_get(&g_ho) != HO_LOCAL || AP_PROOF_BUSY() || aps_sender_active(&g_sender) || g_sender_pending; }   /* 16b: PREPARING..STOPPING (routing, output and key-gesture guards read this) */
static int local_start_blocked(void){ return playback_source() != PB_SRC_LOCAL || ho_get(&g_ho) >= HO_PAUSING; }
/* Slice 14e2: while the machine is CASTING a tap that the scope says replaces the Cast queue (library lists, favourites, plans, the play
 * mode) is posted to the Cast controller instead of being refused; defined with the Cast block below. Books, playlists (slice 14g) and the
 * Up Next jump (14f) still hit the 14a refusal. None of these branches sends a /player frame. */
static int cast_on(void);
static int cast_list_type(int t);
static int cast_select_list(int list_type, const char *name, int pos1, int tap_id);
static int cast_select_favorite(int love_id);
static int cast_select_plan(const mdb_plan_t *plan, int song_id);
static int cast_select_playlist(long pid, int pos1);
static int cast_set_mode(int mode);
static int local_start_refuse(void){
#ifdef DISKOS_TEST_OUTPUTS
    if(!modes_usb_playback_ready()) return 1;
#endif
    if(!local_start_blocked()) return 0;
    ui_toast("Stop beaming to play this on the Disc");
    return 1;
}
static int send_play_mode(int mode){
    if(local_start_blocked()) return -1;   /* backstop: no 0102 frame while casting (state g_mode_applied is left as it was) */
    char m[16]; snprintf(m, sizeof m, "0102000C%04X", mode & 0xFFFF);
    int rc = ipc_send_cmd(m);
    g_mode_applied = (rc == 0 && mode >= 0 && mode <= 4) ? mode : -1;
    return rc;
}
/* The mode the player is using now, -1 if unknown. A UI restart under a still-running player (crash respawn, deploy)
 * gets no reconnect and so no re-send: the player is then still on the mode the previous UI process sent, which it
 * stored in cfg BEFORE sending. If diskOS has never stored a mode it never sends one, so the player is on its own
 * saved PLAY_MODE. */
int ui_play_mode_now(void){
    if(g_mode_applied >= 0) return g_mode_applied;
    if(book_session_active()) return -1;
    int wm = cfg_get_int("work_mode", -1);
    if(wm < 0) return mdb_sysconfig_play_mode();
    if(g_mode_applied == -2 && wm <= 4) return wm;
    return -1;
}
/* Main-thread reconnect intention: bits mean successful enqueue (or unmanaged).
 * Keep frames out of this state so a preference changed while waiting wins. */
static unsigned g_audio_gen, g_audio_done;
static int g_audio_armed, g_audio_pending, g_audio_probe_set, g_audio_retry_set;
static uint32_t g_audio_probe_at, g_audio_retry_at;
void ui_reapply_audio(unsigned gen){
    g_audio_gen = gen; g_audio_armed = 1;
    g_audio_done = 0; g_audio_pending = 1; g_audio_probe_set = 0;
    g_audio_retry_set = 0;
    g_mode_applied = -1;
    modes_output_reset();
}
static void audio_restore_tick(void){
    if(!g_audio_pending) return;
    unsigned gen;
    int confirmed = ipc_confirmed_snapshot(&gen);
    /* The reconnect handler owns arming and invalidation for each generation. */
    if(gen != g_audio_gen) return;
    if(!confirmed){
        uint32_t now = lv_tick_get();
        if(!g_audio_probe_set || (uint32_t)(now - g_audio_probe_at) >= 1000){
            g_audio_probe_set = 1; g_audio_probe_at = now;
            ipc_send_probe("02020008");
        }
        return;
    }
    g_audio_probe_set = 0;
    uint32_t now = lv_tick_get();
    if(g_audio_retry_set && (uint32_t)(now - g_audio_retry_at) < 5000) return;
    g_audio_retry_set = 0;
    int failed = 0;
    /* Scalar restoration only: never send 0666 or initiate an output switch.
     * Config/hardware reads happen outside IPC's lock; each send admits one field. */
    static const char *const keys[] = { "audio_dre", "audio_gain", "audio_filter", "replay_gain",
        "work_mode", "memory_play", "gapless", "max_vol", "balance", "eq_preset" };
    static const int defaults[] = { 1, 0, 1, 0, -1, -1, -1, -1, -100, -1 };
    for(unsigned i = 0; i < sizeof defaults / sizeof *defaults; i++){
        unsigned bit = 1u << i;
        if(g_audio_done & bit) continue;
        int v = cfg_get_int(keys[i], defaults[i]), managed = 1;
        const char *tag = NULL;
        switch(i){
        case 0: tag = "0812"; managed = v >= 0; v = v ? 0 : 1; break;
        case 1: tag = fw_gain_tag(); managed = v >= 0 && tag != NULL; v = !!v; break;
        case 2: tag = "0653"; managed = v >= 0 && v <= 5; break;
        case 3: tag = "0718"; managed = v >= 0 && v <= 2; if(managed && v) v = 3 - v; break;   /* Track/Album -> stock 2/1 */
        case 4: tag = "0102"; if(book_session_active()) v = 4; managed = v >= 0 && v <= 4; break;
        case 5: tag = "0684"; managed = v >= 0 && v <= 2; break;
        case 6: tag = "0647"; managed = v >= 0; v = !!v; break;
        case 7: tag = "0711"; managed = v >= 10; if(v > 120) v = 120; break;
        case 8: tag = "0713"; managed = v >= -10 && v <= 10;
            if(managed && v < 0) v = 0x0100 | -v;
            break;
        case 9: tag = "0689"; managed = v >= 0 && v <= 20; break;
        }
        if(!managed){ g_audio_done |= bit; continue; }
        if(i == 4 && local_start_blocked()) continue; /* keep the restore pending until Cast releases playback */
        char frame[16]; snprintf(frame, sizeof frame, "%s000C%04X", tag, (unsigned)v);
        int rc = ipc_send_automatic(frame, g_audio_gen);
        if(rc == IPC_SEND_DEFERRED) return; /* replacement: reconnect handling arms the new set */
        if(i == 4) g_mode_applied = rc == 0 ? v : -1;
        if(rc == 0) g_audio_done |= bit; /* a real failure stays pending and retains its toast */
        else { failed = 1; break; }
    }
    if(failed){ g_audio_retry_set = 1; g_audio_retry_at = lv_tick_get(); }
    if(g_audio_done == (1u << 10) - 1) g_audio_pending = 0;
}
/* When a play triggers a full list rebuild (seconds), we show "Starting..." and
 * confirm via the next a2 track update (the verified oracle); g_play_pending holds
 * the start tick (0 = nothing pending). Track and stream evidence retire it. */
/* Main loop is the controller's only owner. RX hands off copied evidence. */
static int opus_title_log_allowed(void){
    struct stat st;
    return fstat(STDERR_FILENO,&st)==0 &&
        (!S_ISREG(st.st_mode) || st.st_size<=256*1024-192);
}
static void opus_title_tick(void){
    static opus_title_worker *worker;
    static int attempted, active;
    static uint64_t token=UINT64_MAX;
    ipc_title_event event; ipc_get_title_event(&event);
    if(!attempted){ worker=otw_create(NULL,NULL); attempted=1; }
    if(!worker){
        if(event.state.player_confirmed && !event.state.title_ready &&
           ipc_publish_title(&event,event.player_title,IPC_TITLE_FILENAME) && opus_title_log_allowed())
            fprintf(stderr,"opus-title: outcome=error reason=worker-unavailable\n");
        return;
    }
    otw_library_commit(worker,ipc_library_epoch());
    for(unsigned polls=0;;polls++){
        track_state_t *s=&event.state;
        if(token!=s->playback_token){ otw_identity_end(worker); token=s->playback_token; active=0; }
        otw_player_generation(worker,s->player_generation);
        if(s->player_confirmed && (active || !s->title_ready)){
            active=1;
            unsigned flags=((s->is_cue_valid && s->is_sacd_valid) ||
                (s->is_cue_valid && s->is_cue) || (s->is_sacd_valid && s->is_sacd) ? OTW_KIND_KNOWN : 0) |
                (s->is_cue_valid && s->is_cue ? OTW_CUE : 0) |
                (s->is_sacd_valid && s->is_sacd ? OTW_SACD : 0);
            otw_identity id={s->player_generation,s->song_id_raw,s->pos_id_raw,s->song_id_valid,s->pos_id_valid};
            otw_submit(worker,id,s->path,event.player_title,flags);
        }
        /* Bound retries under sustained RX changes, after reconciling the latest evidence. */
        if(polls==2) return;
        struct timespec now; clock_gettime(CLOCK_MONOTONIC,&now);
        otw_commit commit;
        if(!otw_poll(worker,(uint64_t)now.tv_sec*1000+now.tv_nsec/1000000,&commit)) return;
        int freeze=commit.result.outcome==OPUS_TITLE_NOT_APPLICABLE ? IPC_TITLE_STOCK :
                   commit.result.outcome==OPUS_TITLE_FOUND ? IPC_TITLE_TAG : IPC_TITLE_FILENAME;
        int diagnostic=!event.state.title_ready && commit.result.outcome!=OPUS_TITLE_FOUND;
        if(ipc_publish_title(&event,commit.result.title,freeze)){
            if(diagnostic && opus_title_log_allowed()){
                static const char *const outcomes[]={"found","absent","not-applicable","error"};
                static const char *const reasons[]={"none","io","malformed","limit","value","changed","cancelled"};
                const char *failure=commit.failure==OTW_FAILURE_TIMEOUT ? "timeout" :
                    commit.failure==OTW_FAILURE_WORKER ? "worker" : "none";
                fprintf(stderr,"opus-title: outcome=%s reason=%s failure=%s kind=%s\n",
                    outcomes[commit.result.outcome],reasons[commit.result.reason],failure,
                    commit.key.flags==OTW_KIND_KNOWN ? "plain" : "unknown/virtual");
            }
            if(!freeze) active=0;
            return;
        }
        /* IPC copied newer evidence on rejection. No controller call spans its lock. */
        otw_reject_commit(worker);
    }
}
static uint32_t g_play_pending = 0;
/* Playback-start monitor: metadata is progress; raw a2 state is not play proof. */
#ifndef PLAY_PCM_GLOB
#define PLAY_PCM_GLOB "/proc/asound/card*/pcm*p/sub*/status"
#endif
static int play_pcm_running(void){
    glob_t paths;
    if(glob(PLAY_PCM_GLOB, 0, NULL, &paths) != 0){
        globfree(&paths);
        return 0;
    }
    int running = 0;
    for(size_t i = 0; i < paths.gl_pathc && i < 16 && !running; i++){
        char buf[512];
        int fd = open(paths.gl_pathv[i],
                      O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if(fd < 0) continue;
        ssize_t n = read(fd, buf, sizeof buf - 1);
        close(fd);
        if(n > 0){
            buf[n] = 0;
            running = strstr(buf, "state: RUNNING") != NULL;
        }
    }
    globfree(&paths);
    return running;
}

/* Track fields are copied before the send. The transport epoch includes
 * the successfully queued request. Serial distinguishes requests at one tick. */
static struct {
    uint32_t request, at;
    unsigned serial, pos_seq, generation, transport;
    uint64_t token;
    long position, duration;
    int have_track, playing, provisional;
} g_play_pre;

static void play_request_arm(const track_state_t *cur, int was_playing){
    g_play_pending = lv_tick_get();
    if(!g_play_pending) g_play_pending = 1;

    g_play_pre.serial++;
    g_play_pre.request = g_play_pre.at = g_play_pending;
    g_play_pre.pos_seq = cur->pos_seq;
    g_play_pre.position = cur->position_ms;
    g_play_pre.generation = cur->player_generation;
    g_play_pre.transport = ipc_transport_seq();
    g_play_pre.token = cur->playback_token;
    g_play_pre.duration = cur->duration_ms;
    g_play_pre.have_track = cur->have_track;
    g_play_pre.playing = was_playing;
    g_play_pre.provisional = cur->provisional;
}

/* Routine observations are at least 500 ms apart. A terminal decision
 * may force one fresh observation, without duplicating a read at this tick. */
static int play_pcm_seen(uint32_t now, int fresh){
    static uint32_t at;
    static int valid, running;
    if(!valid || now - at >= 500 || (fresh && at != now)){
        running = play_pcm_running();
        at = now;
        valid = 1;
    }
    return running;
}

/* Only a track/restart transition attributes advances to this request.
 * A stopped snapshot near zero is ambiguous: preserve possible start
 * evidence to avoid a late error, but never use it to record health. */
static int play_start_failed(const track_state_t *st){
    static uint32_t request, progress, pos_at, adv_at;
    static unsigned serial, pos_seq, generation, transport;
    static uint64_t token;
    static long position, duration;
    static int active, had_track, seed, advances;
    static int attrib, started, possible, may_start, seen;

    uint32_t now = lv_tick_get();
    if(!g_play_pending){
        active = 0;
        return 0;
    }
    if(!active || request != g_play_pending ||
       serial != g_play_pre.serial){
        active = 1;
        request = g_play_pending;
        serial = g_play_pre.serial;
        progress = request;
        advances = attrib = started = possible = seen = 0;
        may_start = seed = 0;

        if(g_play_pre.request == request){
            pos_at = g_play_pre.at;
            pos_seq = g_play_pre.pos_seq;
            position = g_play_pre.position;
            generation = g_play_pre.generation;
            transport = g_play_pre.transport;
            token = g_play_pre.token;
            duration = g_play_pre.duration;
            had_track = g_play_pre.have_track;
            seed = g_play_pre.provisional;
            may_start = !g_play_pre.playing &&
                        (!had_track || position <= 1500);
        } else {
            pos_at = now;
            pos_seq = st->pos_seq;
            position = st->position_ms;
            generation = st->player_generation;
            transport = ipc_transport_seq();
            token = st->playback_token;
            duration = st->duration_ms;
            had_track = st->have_track;
        }
    }

    /* A new player or another transport attempt supersedes this request. */
    if(generation != st->player_generation ||
       transport != ipc_transport_seq()){
        g_play_pending = 0;
        active = 0;
        return 0;
    }

    if(seed && st->player_confirmed){
        /* First real metadata corrects a presentation seed, not a start. */
        seed = 0;
        attrib = 0;
        advances = 0;
        progress = now;
        token = st->playback_token;
        duration = st->duration_ms;
        had_track = st->have_track;
        pos_seq = st->pos_seq;
        position = st->position_ms;
        pos_at = now;
    } else if(token != st->playback_token ||
              had_track != st->have_track){
        progress = now;
        advances = 0;
        attrib = !seed && st->have_track &&
                 st->player_confirmed && !st->provisional;
        token = st->playback_token;
        duration = st->duration_ms;
        had_track = st->have_track;
        pos_seq = st->pos_seq;
        position = st->position_ms;
        pos_at = now;
    } else if(duration != st->duration_ms){
        /* Metadata progress buys time but establishes no attribution. */
        progress = now;
        advances = 0;
        duration = st->duration_ms;
        pos_seq = st->pos_seq;
        position = st->position_ms;
        pos_at = now;
    }

    if(st->pos_seq != pos_seq){
        long long delta = (long long)st->position_ms - position;
        uint32_t gap = now - pos_at;
        long long slack = (long long)gap + 1500;
        int fresh = st->have_track && st->player_confirmed &&
                    !st->provisional &&
                    (int32_t)(st->pos_seq - st->path_seq) > 0;
        int wrap = delta < 0 && duration > 0 &&
                   position >= 0 && position <= duration &&
                   st->position_ms >= 0 &&
                   st->position_ms <= duration &&
                   (long long)duration - position +
                       st->position_ms <= slack;

        if(fresh && delta != 0) progress = now;
        if(fresh && ((delta > 0 && delta <= slack) || wrap)){
            advances++;
            seen = 1;
            adv_at = now;
            if(attrib) started = 1;
            else if(may_start) possible = 1;
        } else {
            advances = 0;
            if(fresh && !wrap && delta < -1500)
                attrib = 1;
        }

        pos_seq = st->pos_seq;
        position = st->position_ms;
        pos_at = now;
        if(advances >= 2 && (attrib || possible)){
            g_play_pending = 0;
            if(attrib){
                void system_ota_note_playback(void);
                system_ota_note_playback();
            }
            active = 0;
            return 0;
        }
    }

    /* Unobserved rebuild: 15s. Progress: 6s quiet window. Hard limit: 45s. */
    uint32_t age = now - request;
    if(age < 45000 && (age < 15000 || now - progress < 6000))
        return 0;

    /* Established or ambiguous brief starts must not produce a late error.
     * Neither branch records health here. */
    if(started || possible){
        g_play_pending = 0;
        active = 0;
        return 0;
    }

    int final = age >= 45000;
    int out = seen && now - adv_at < 6000;
    if(!out) out = play_pcm_seen(now, final);
    if(!out && !final) out = play_pcm_seen(now, 1);
    if(out){
        if(final){
            g_play_pending = 0;
            active = 0;
        }
        return 0;
    }
    return 1;
}
/* End playback-start monitor. */
/* Startup route recovery and V2.40 LOCALPLAYER work-mode one-shot. The latter's mechanism (RE'd from mq_player_v240):
 *  - v2.40's player needs 0666(local route)+0657(LOCALPLAYER work-mode) set at runtime or local
 *    start_local fails ("work mode NULL"/NO_WORK_MODE -> g_fiio_local null). Protocol 0657=8 maps to
 *    internal work-mode 1 (LOCALPLAYER); 0 = NO_WORK_MODE.
 *  - WHY an early 0657 doesn't stick: an async mode-control thread (player 0x4dca64) keeps running AFTER
 *    the /player command server goes live. It runs ~50x100ms polls + up to ~2s of 1s sleeps (~7s worst
 *    case), calling close_player() (resets work-mode to 0) and re-initing per late hardware state - which
 *    clobbers any 0657 sent inside that window. So we wait past it (~8s guard; we use 9s) before sending.
 *  - WHY there is no a607 oracle on /ui: the 0607 query handler writes its a607 reply to a SEPARATE
 *    fd-based transport (mask 0, raw write to fd 0x83e5f4), never the /ui mqueue - so we can never see it.
 *    There is NO deterministic /ui frame meaning "late init finished". a1=needs playback, a2=server
 *    liveness only, a714=volume. The best anchor is: solicit a2 with 02020008, then a fixed settle delay.
 *  - IDLE PLAYER IS SILENT: a fresh cold-boot player emits NOTHING unsolicited, so ipc_rx_frames() stays
 *    0 forever unless we poke it. We therefore actively send 02020008 every tick until it answers (a2),
 *    anchor the settle timer on that first response. The V2.40/V2.57 local init then sends 0666+0657
 *    once per player generation; the saved-BT-route check runs only once per UI process. Both require
 *    Local source + analog output intent (g_route_mac empty), and wait while a play is pending. */
static unsigned g_play_sent_gen = 0xFFFFFFFFu;   /* ipc generation in which a play command was last sent: that generation's one-shot is moot */
static uint32_t g_play_sent_at;
static unsigned g_play_track_seen_gen = 0xFFFFFFFFu;
void ui_note_transport_sent(void){ g_play_sent_gen = ipc_generation(); g_play_sent_at = lv_tick_get(); }
/* A sent play can precede its first track reply. A loaded track may still be paused,
 * so wait for the player to unload it and for the last play evidence to age out. */
static int startup_playback_busy(unsigned gen){
    if(g_playing) g_play_track_seen_gen = gen;
    if(g_play_pending || g_playing || book_session_active()) return 1;
    if(g_play_sent_gen != gen) return 0;
    track_state_t st; ipc_get_state(&st);
    if(st.have_track) g_play_track_seen_gen = gen;
    return st.have_track || g_play_track_seen_gen != gen || lv_tick_elaps(g_play_sent_at) < 10000;
}
/* The start monitor has given up and no output is running. Without this a play into a saved Bluetooth output whose speaker is
 * gone would count as busy for good, and the recovery that ends that output would never come. A track the player itself has
 * named may only be paused: that one waits as before. */
static void play_never_started(void){
    track_state_t st; ipc_get_state(&st);
    if(st.have_track && st.player_confirmed) g_play_track_seen_gen = g_play_sent_gen;
    else if(g_play_track_seen_gen != g_play_sent_gen) g_play_sent_gen = 0xFFFFFFFFu;
}
/* Read age once per generation. An old idle player can skip local-init settling,
 * but route recovery still requires a current reply and replacement settling. */
static int startup_player_old(void){
    long pid, hz = sysconf(_SC_CLK_TCK);
    unsigned long long start;
    if(hz <= 0 || route_player_identity(&pid, &start) < 0) return 0;
    char path[sizeof ROUTE_PROC_ROOT + 16];
    if(snprintf(path, sizeof path, "%s/uptime", ROUTE_PROC_ROOT) >= (int)sizeof path) return 0;
    FILE *f = fopen(path, "r");
    if(!f) return 0;
    double uptime = 0;
    int ok = fscanf(f, "%lf", &uptime) == 1;
    fclose(f);
    return ok && uptime >= 0 && uptime - (double)start / (double)hz >= 12.0;
}
/* 0666 updates the player's live output first; its saved OUT_DEV is written by the
 * player's bulk config save. There is no verified /ui reply for the live out_dev.
 * A saved BT route is therefore a conservative startup recovery hint. */
static int startup_saved_bt_route(void){
    char buf[32] = {0};
    ui_run_cap_bounded("sqlite3 /usr/data/fiio/db/sysconfig.db 'SELECT OUT_DEV FROM SYSCONFIG WHERE ID=1' 2>/dev/null",
                       buf, sizeof buf, 250);
    if(!strcmp(buf, "2\n") || !strcmp(buf, "2")) return 1;
    if(!strcmp(buf, "6\n") || !strcmp(buf, "6") || !strcmp(buf, "4\n") || !strcmp(buf, "4")) return 0;
    return -1;   /* absent, locked, malformed or unreadable: do not infer BT */
}
/* Same A2DP PCM evidence as bt.c's auto-route poll. The completion marker makes
 * an empty successful list distinct from a failed or timed-out bluealsa probe. */
static int startup_connected_sink(const char *mac){
    if(cfg_get_int("bt_on", 0) != 1) return 0;   /* Bluetooth is off by user intent: no auto-route */
    char buf[2048] = {0};
    ui_run_cap_bounded("if ! pidof bluealsa >/dev/null 2>&1; then echo DISKOS_NO_BLUEALSA; "
                       "else bluealsa-cli list-pcms 2>/dev/null && printf '\\nDISKOS_LIST_DONE\\n'; fi",
                       buf, sizeof buf, 250);
    if(strstr(buf, "DISKOS_NO_BLUEALSA\n")) return 0;
    if(!strstr(buf, "DISKOS_LIST_DONE\n")) return -1;
    if(!mac || !mac[0]) return strstr(buf, "a2dpsrc") != NULL;
    char needle[32]; snprintf(needle, sizeof needle, "dev_%s/a2dpsrc", mac);
    for(char *p=needle; *p; p++) if(*p == ':') *p = '_';
    route_uppercase(needle, needle, sizeof needle);
    route_uppercase(buf, buf, sizeof buf);
    return strstr(buf, needle) != NULL;
}
/* 1 = this generation needs no other local init, 0 = normal init may continue,
 * -1 = evidence or a route send is pending. An inconclusive sink probe waits
 * at least five seconds before another shell probe on this generation. */
static int startup_route_reconcile(void){
    static unsigned sink_retry_gen = 0xFFFFFFFFu;
    static uint32_t sink_retry_at = 0;
    if(g_startup_route_checked) return 0;
    unsigned gen;
    if(!ipc_confirmed_snapshot(&gen) || ui_player_settling()) return -1;
    if(modes_output_route() != OUT_INTERNAL || cfg_get_int("spdif", 0)){
        g_startup_route_checked = 1; return 0;
    }
    if(sink_retry_gen == gen && lv_tick_elaps(sink_retry_at) < 5000) return -1;
    /* A route from this live player is newer than its bulk-saved OUT_DEV. */
    if(!g_route_mac[0]){
        int saved_bt = startup_saved_bt_route();
        if(saved_bt <= 0){ g_startup_route_checked = 1; return 0; }
    }
    int sink = startup_connected_sink(g_route_mac);
    if(sink < 0){ sink_retry_gen = gen; sink_retry_at = lv_tick_get(); return -1; }
    if(sink){ g_startup_route_checked = 1; return 1; }   /* the auto-route poll owns this speaker */
    if(route_analog(1) < 0) return -1;
    g_startup_route_checked = 1;
    return 1;   /* route_analog logs the single recovery line */
}
/* V2.73 starts with SPDIF when stock saved it on, which leaves the headphones silent. V2.57's local init ends that; here ask
 * (0824) and go back to the Internal DAC once per player. A UI that restarted under a loaded song, playing or paused (adopt), only
 * shows it: 0657 8 would unload that song. Audio Source > Local then brings the headphones back.
 * 1 = nothing left to do for this player, 0 = call again. */
static int output_boot_done(unsigned gen, int adopt){
    static unsigned at_gen = 0xFFFFFFFFu;
    static int found, asks, tries;
    static uint32_t asked_at;
    unsigned g, seq;
    if(at_gen != gen){ at_gen = gen; found = asks = tries = 0; }
    int route = modes_output_route();
    if(found ? route != OUT_SPDIF : route == OUT_USB || modes_output_spdif_chosen()) return 1;   /* off again, or the user chose it in this player */
    if(ui_output_blocked()) return 0;
    int v = ipc_spdif_report(&g, &seq);
    if(v < 0 || g != gen){
        if(asks && lv_tick_elaps(asked_at) < 1000) return 0;
        if(asks++ >= 10) return 1;   /* no answer: leave the output alone */
        asked_at = lv_tick_get();
        ipc_send_probe("08240008");
        return 0;
    }
    modes_output_observe(v, gen);
    track_state_t st; ipc_get_state(&st);
    if(!v || (adopt && (g_playing || st.have_track || st.path_unavailable))) return 1;
    found = 1;
    if(tries++ >= 3) return 1;   /* still SPDIF, and shown as SPDIF: Local in Audio Source tries again */
    ui_set_output(0);
    return 0;
}
static void localplayer_workmode_cb(lv_timer_t *t){
    if(fw_beam_interlock() && ui_cast_session_active()) return;
    /* These commands drive the player and its USB/card ownership, so they need the same admission as any
     * other card access: a qualified launch verdict, SD not held, no decoder fault. A pending verdict waits
     * (the timer retries), it is never a reason to go ahead. */
    if(!ui_local_playback_allowed()) return;
    static unsigned done_gen = 0xFFFFFFFFu;   /* generation whose one-shot we've already sent */
    static unsigned wait_gen = 0xFFFFFFFFu;   /* generation whose settle timer is running */
    static uint32_t wait_start = 0;
    static unsigned age_gen = 0xFFFFFFFFu;
    static int player_old = 0;
    static unsigned out_gen = 0xFFFFFFFFu;    /* generation whose saved SPDIF output has been dealt with (V2.73) */
    int per_player = fw_needs_localplayer_init() || fw_output_boot_query();   /* else one startup check, then the timer goes */
    if(ui_get_source_mode() != 0) return;                     /* only while Local source */
    if(modes_output_busy()) return;                            /* an output switch owns 0666/0642/0657 right now */
    unsigned gen = ipc_generation();
    if(age_gen != gen){ age_gen = gen; player_old = !g_startup_route_checked && startup_player_old(); }
    if(!g_startup_route_checked && player_old && ipc_confirmed_snapshot(&gen) && !ui_player_settling() && !startup_playback_busy(gen)){
        /* V2.73: ask for the live output first, or an older saved Bluetooth output is "recovered" over a paused song on SPDIF */
        if(fw_output_boot_query() && !g_route_mac[0] && out_gen != gen){
            if(!output_boot_done(gen, player_old)) return;
            out_gen = gen;
        }
        int startup = startup_route_reconcile();
        if(startup > 0) done_gen = gen;
        if(startup > 0 && !per_player){
            lv_timer_del(t); return;
        }
    }
    if(g_play_pending || book_session_active()) return;
    if(gen == done_gen) return;
    if(!ipc_confirmed_snapshot(&gen)){ ipc_send_probe("02020008"); return; }
    uint32_t now = lv_tick_get();
    if(wait_gen != gen){ wait_gen = gen; wait_start = now; return; }   /* first response this gen -> start settle */
    if(now - wait_start < 9000) return;                        /* settle past the ~7s mode-control-thread window */
    if(fw_output_boot_query() && out_gen != gen && !g_route_mac[0]){   /* before the idle wait: a song started early must be heard */
        if(!output_boot_done(gen, player_old)) return;
        out_gen = gen;
    }
    if(!g_startup_route_checked && startup_playback_busy(gen)) return;
    int startup = startup_route_reconcile();
    if(startup < 0) return;
    if(g_route_mac[0]){ done_gen = gen; if(!per_player) lv_timer_del(t); return; }
    if(!per_player){ lv_timer_del(t); return; }
    if(startup > 0){ done_gen = gen; return; }
    if(!fw_needs_localplayer_init()){ done_gen = gen; return; }
    if(g_play_sent_gen == gen){                                /* a play was started this generation (the play path sends its own preamble while stopped): g_playing is only inferred, so never risk 0666 mid-stream */
        done_gen = gen;
        fprintf(stderr,"v2.40 workmode: local-init skipped, play already sent (gen %u)\n", gen); fflush(stderr);
        return;
    }
    /* Already PLAYING locally (the user started a song inside the settle window): the player has a working local
     * route and work-mode and the card isn't exported - exactly the state this one-shot exists to establish - and
     * 0666 would close the stream mid-song (seen live on V2.57). Count this generation as initialised. */
    if(g_playing){
        done_gen = gen;
        fprintf(stderr,"v2.40 workmode: local-init skipped, already playing (gen %u)\n", gen); fflush(stderr);
        return;
    }
    /* USB gadget selector -> Local/no-export: tears down any mass-storage the stock player
     * auto-bound from a persisted WORK_MODE=4 (recovers hand-deploys + belt-and-suspenders for
     * the flashed boot gate). Sent past the settle window so the async mode-control thread can't
     * clobber it. If the send fails, DON'T mark this generation done - retry next tick rather than
     * leave the card exported. */
    if(modes_local_init(1) < 0) return;   /* initialise Internal/SPDIF or defer to the USB watcher */
    done_gen = gen;   /* only mark this generation initialised once ALL three commands were actually sent */
    fprintf(stderr,"v2.40 workmode: local-init sent once (gen %u)\n", gen); fflush(stderr);
}
void ui_rescan_library(void){
    if(scanner_active()){ if(scanner_cancel()) ui_toast("Cancelling scan..."); return; }   /* refused once it is committing: completion reports */   /* the row reads "Stop" while a scan runs */
    if(!ui_local_playback_allowed()){ ui_toast("Return to local playback to scan"); return; }
    if(!sd_io_allowed()){ ui_toast("SD card is not ready"); return; }
    if(scanner_start() != 0){ ui_toast("Couldn't start library scan"); return; }
    ui_toast("Scanning library...");
}
/* Poll for scan completion: reload the library from the rebuilt DB, refresh the view, toast. */
/* 1 once every .m4b has been moved out of SONG into BOOKS. Until then a music play (which the stock player
 * builds server-side from the unfiltered SONG table) could queue a book, so the play path gates on this. */
static int g_books_migrated = 0;
static int books_ensure_migrated(void){
    if(g_books_migrated) return 1;
    if(mdb_migrate_books()){ g_books_migrated = 1; return 1; }   /* idempotent: a no-op when SONG has no .m4b */
    return 0;
}
/* Retry book migration off the main loop until it succeeds, then stop. mdb_migrate_books can fail on a
 * transient reader lock at startup; without a retry a .m4b left in SONG would keep leaking into the stock
 * player's music queue for the whole session. Idempotent, so re-running once the lock clears is safe. */
static void migrate_books_retry_cb(lv_timer_t *t){
    if(books_ensure_migrated()) lv_timer_del(t);   /* 1 = clean or committed -> done */
}
/* Port playlists on upgrade (e.g. a pre-1.2.0 diskOS library on V2.57): stock's player creates its own playlist index
 * (placeholder names "custom list <id>", missing later diskOS playlists) when it first starts, possibly after the UI. So
 * reconcile from boot, retrying until the index exists and agrees - never waiting for the user to open Playlists.
 * Bounded: 5 s apart for 5 minutes; every playlist listing syncs again anyway. */
static void playlist_port_cb(lv_timer_t *t){
    static int tries;
    if(mdb_playlist_sync_registry() == 2 || ++tries >= 60) lv_timer_del(t);
}
static void library_refresh_views(void){
    g_library_refreshing = 1;
    library_ensure_capacity();
    library_refresh();
    search_refresh();
    if(screen_current() == SCR_ALBUMWALL) albumwall_refresh();
    else albumwall_prewarm_seed();
    g_library_refreshing = 0;
}
static void library_poll_changes(void){
    static uint32_t retry_at;
    if(scanner_active() || !sd_io_allowed()) return;
    if(!g_library_reload && !g_library_check && !mdb_load_failed()) return;
    if(mdb_load_failed() && screen_current() == SCR_LIBRARY &&
       (screen_backdrag_owned() || screen_backdrag_settling())) return;
    if(mdb_load_failed() && lv_tick_elaps(retry_at) < 2000) return;
    retry_at = lv_tick_get();
    /* Keep catalogue pointers alive until every visible list has been rebuilt. */
    if(!mdb_ui_read_begin()) return;
    int recovering = mdb_load_failed(), changed;
    if(g_library_reload){ mdb_load(); changed = mdb_catalog_changed(); }
    else changed = mdb_refresh_external();
    if(mdb_load_failed()){ mdb_ui_read_end(); return; }
    g_library_reload = g_library_check = 0;
    if(changed || recovering) library_refresh_views();
    mdb_ui_read_end();
}
static void scanner_poll(lv_timer_t *t){
    (void)t;
    if(scanner_take_finished()){
        int oc = scanner_outcome();
        /* Preserve a commit across a newer running scan or unavailable SD. */
        if(scanner_take_committed()) g_library_reload = 1;
        library_poll_changes();
        int done=0, total=0; scanner_progress(&done, &total);
        int skipped = scanner_skipped();
        int unsup = scanner_unsupported();   /* AAC/M4A/OGG/... present but not indexable yet */
        char b[160];   /* translated: one key per count form (a count of one has its own sentence) */
        if(mdb_load_failed()) snprintf(b, sizeof b, "%s", tr("Library busy - reopen to refresh"));  /* DB error on RELOAD (busy/IO): the shown list is stale/empty, so don't claim the scan's count */
        else if(oc == SCAN_OUT_CANCELLED) snprintf(b, sizeof b, "%s", tr("Scan cancelled"));   /* rolled back: the library is exactly as it was */
        else if(oc == SCAN_OUT_NO_SD)  snprintf(b, sizeof b, "%s", tr("Insert an SD card to scan"));    /* SD not mounted; library kept */
        else if(oc == SCAN_OUT_FAILED) snprintf(b, sizeof b, "%s", tr("Scan failed - library kept"));   /* before any count branch: a failure with 0 files counted is not "No music found" */
        else if(total==1 && skipped>0) snprintf(b, sizeof b, tr("Scanned 1 song; skipped files: %d"), skipped);
        else if(total>0 && skipped>0)  snprintf(b, sizeof b, tr("Scanned %d songs; skipped files: %d"), total, skipped);
        else if(total==1 && unsup>0)   snprintf(b, sizeof b, tr("Scanned 1 song (%d unsupported)"), unsup);
        else if(total>0 && unsup>0)    snprintf(b, sizeof b, tr("Scanned %d songs (%d unsupported)"), total, unsup);
        else if(total==1)    snprintf(b, sizeof b, "%s", tr("Scanned 1 song"));
        else if(total>0)     snprintf(b, sizeof b, tr("Scanned %d songs"), total);
        else if(done>0)      snprintf(b, sizeof b, "%s", tr("Scan failed - library kept"));   /* rolled back */
        else if(skipped>0)   snprintf(b, sizeof b, tr("Couldn't read %d files - library kept"), skipped);
        else if(unsup==1)    snprintf(b, sizeof b, "%s", tr("No music found (1 unsupported file)"));
        else if(unsup>0)     snprintf(b, sizeof b, tr("No music found (%d unsupported files)"), unsup);
        else                 snprintf(b, sizeof b, "%s", tr("No music found"));
        ui_toast(b);
    } else library_poll_changes();
}
static unsigned g_play_last_gen = 0xFFFFFFFFu; static uint32_t g_play_last_tick = 0;   /* generation + tick of the last play command we sent */
/* Is a previous play still starting? g_playing lags the stream by seconds and 0666 under it releases the local output. */
static int play_recent(void){ return g_play_pending || (g_play_last_gen == ipc_generation() && lv_tick_elaps(g_play_last_tick) < 10000); }
static void play_note_sent(void){ g_play_last_gen = ipc_generation(); g_play_last_tick = lv_tick_get(); }
/* Authoritative play state (the main loop normalizes the unreliable raw st.state into g_playing:
 * 1=playing while position advances, else 0). Exposed so lastfm/route logic share ONE source of
 * truth instead of re-deriving play/pause from position deltas. */
int ui_is_playing(void){ return g_playing; }
/* Slice 15a: the play state the Now Playing / Home / saver surfaces draw: the facade's while casting, else exactly g_playing. */
int ui_view_playing(void){ const pb_snapshot *f = playback_effective(); return f->source != PB_SRC_LOCAL ? f->v.playing != 0 : g_playing; }
/* 1 = Local is the settled source and plays to Bluetooth headphones. Choosing Local again would move the sound to the wired
 * output while the headphones stay connected (seen on V2.73, 2026-12-26). */
int ui_local_on_bt(void){
    return ui_get_source_mode() == 0 && ui_detect_source_mode() == 0 && g_route_mac[0] && ipc_output_bt() != 0 && !ui_source_switch_failed() && !ui_source_switch_pending();
}
/* Admission for an output-route switch (modes.c): NULL = go, else the toast reason. 0666 re-inits the output, so never
 * during a start-up, a book, another source, a BT route or the post-restart settle. */
const char *ui_output_blocked(void){
    if(!fw_output_switchable()) return N_("Source switching unavailable on this firmware");
    if(!ui_local_playback_allowed()) return N_("SD card is not ready");
    if(ui_get_source_mode() != 0) return N_("Return to local playback first");
    if(g_route_mac[0]) return N_("Bluetooth output is active");
    if(ui_player_settling()) return N_("Player is starting - try again");
    if(play_recent()) return N_("Player is busy - try again");
    if(book_session_active()) return N_("Stop the audiobook first");
    if(fw_os_ver() == 273 && ui_source_switch_pending()) return N_("Switching...");   /* no 0666/0657 behind a running 06d5 */
    return NULL;
}

/* Optimistic play/pause icon hint. Play state is INFERRED from position advance with a grace period,
 * so the transport glyph lags ~1s when PAUSING (the position stops but the inference waits before it
 * flips to paused); resuming is instant because the position advances immediately. On a play/pause tap
 * we predict the new state and show it at once; the real inference reconciles a beat later. Main-thread
 * only (taps + the glyph refresh both run on the LVGL loop), so no locking. */
static int      g_pp_hint = -1;          /* -1 none; 0 predict paused; 1 predict playing */
static uint32_t g_pp_hint_until = 0;
/* The screens are redrawn on a changed track or play state only. A tap that starts nothing (empty queue, a speaker that is
 * gone) changes neither, so the predicted glyph would stay: redraw once when the prediction ends. */
static lv_timer_t *g_pp_timer;
static void pp_hint_end(lv_timer_t *t){ (void)t; g_pp_timer = NULL; ui_refresh_next(); }
void ui_pp_tap_hint(void){               /* a toggle tap -> predict the opposite of the current state */
    g_pp_hint = ui_pp_icon_playing(g_playing) ? 0 : 1;
    g_pp_hint_until = lv_tick_get() + 2200; /* exceeds the 1600ms position-inference grace */
    if(g_pp_timer) lv_timer_delete(g_pp_timer);
    g_pp_timer = lv_timer_create(pp_hint_end, 2200, NULL);
    if(g_pp_timer) lv_timer_set_repeat_count(g_pp_timer, 1);
}
int ui_pp_icon_playing(int real_playing){
    if(g_pp_hint >= 0){
        if((int32_t)(lv_tick_get() - g_pp_hint_until) >= 0){ g_pp_hint = -1; }        /* window lapsed -> trust real */
        else return g_pp_hint;                                        /* still lagging -> show prediction */
    }
    return real_playing;
}
/* set absolute volume 0..120 via the decoded 0715 command (class-2:
 * 0715 + LEN(000C) + <level 4hex>).  The player maps this through the same
 * cs43131 gain path as the hardware vol keys. Never above Max Volume (ui_volume_clamp). */
int ui_set_volume(int vol){
    unsigned gen = ipc_generation();   /* read BEFORE the clamp: the level goes only to the player it was checked for */
    vol = ui_volume_clamp(vol);
    char f[16]; snprintf(f, sizeof f, "0715000C%04X", vol);
    int rc = ipc_send_level(f, gen);
    fprintf(stderr,"set volume %d -> %s (rc=%d)\n", vol, f, rc); fflush(stderr);
    return rc;   /* 0 = queued OK, -1 = send failed (caller can retry) */
}
/* ---- Max Volume on the local output ----
 * The player stores the Max Volume cap (0711) and applies it to the volume keys, but NOT to 0715, the absolute level
 * (stock behaviour). So every level diskOS sends for the local output is clamped here first:
 *  1. diskOS's own Max Volume setting (cfg max_vol 10..120, the rule of the startup restore's 0711, audio_restore_tick);
 *  2. without one, the player's own cap, asked with 0710 (reply a710, see ipc_a710_cap). A missing setting is not 120:
 *     the player may hold a cap set before diskOS (stock UI or an older diskOS);
 *  3. while neither is known (the a710 reply normally arrives within one frame), no increase: the level THIS player last
 *     reported is the ceiling (0 before its first report; ipc.c forgets both on a player restart). Lowering always works.
 *     V2.09 and V2.28 do not answer 0710 (ipc_a710_cap), so there the player is not asked: without a diskOS setting
 *     the reported level stays the ceiling.
 * Bluetooth output keeps its own volume, which stock's dial does not cap either: no cap there, but only once
 * a 0666 to the Bluetooth mux reached this player (ipc_output_bt). The remembered BT MAC alone is not enough: a partial
 * return to analog keeps it (route_analog). A Cast/AirPlay receiver never reaches this path (playback_volume sends to
 * the receiver). */
int ui_maxvol_setting(void){
    int v = cfg_get_int("max_vol", -1);
    return v < 10 ? -1 : v > VOL_MAX ? VOL_MAX : v;   /* the startup restore's rule (audio_restore_tick case 7) */
}
int ui_volume_cap(void){
    if(g_route_mac[0] && ipc_output_bt() == 1) return VOL_MAX;
    int v = ui_maxvol_setting();
    if(v >= 0) return v;
    static unsigned asked_gen; static uint32_t asked_at; static int asked, tried;
    unsigned gen = ipc_generation();
    v = ipc_player_max_vol();
    int fw = fw_os_ver();
    /* no 0710 reply on V2.09 / V2.28; V2.73 on: 0710 sends the same a710 byte (P273@0x52f848 = P257@0x4ee45c) */
    if(fw != 240 && fw != 257 && fw != 273) return v;
    /* ask once per player generation, again while no reply arrived; at most one query a second */
    if((!asked || asked_gen != gen || v < 0) && (!tried || lv_tick_elaps(asked_at) >= 1000)){
        tried = 1; asked_at = lv_tick_get();
        if(ipc_send_probe("07100008") == 0){ asked = 1; asked_gen = gen; }
    }
    return v;
}
int ui_volume_clamp(int vol){
    if(vol < 0) vol = 0;
    if(vol > VOL_MAX) vol = VOL_MAX;
    int cap = ui_volume_cap();
    if(cap < 0){ track_state_t st; ipc_get_state(&st); cap = st.volume_seq ? st.volume : 0; }
    return vol > cap ? cap : vol;
}
/* After Max Volume is set (Settings), like stock's Max Volume page (V2.57 U 0x4601dc-0x460218, 0x45ffd8-0x460014: 0711,
 * then 0715 with the new cap when its local level is above it): the player's 0711 only stores the cap (P 0x4ee4a8-
 * 0x4ee4d4), so without this the level stays above the limit the user just set. Not on Bluetooth (own volume, not
 * capped by stock: a proven BT mux, or a BT route whose mux is not yet proven) or a receiver. The edit stays
 * armed for this player generation and output route (ipc_fit_edit): a later report above it (a key press or a level in
 * flight) is lowered again from the main loop, and a pending reduction is not undone by an upward edit. Returns 1 when
 * a lower level was queued (the player's a714 confirms it). */
int ui_volume_fit_cap(int cap){
    if(cap < 0) cap = 0;
    return ipc_fit_edit(playback_source() == PB_SRC_LOCAL ? cap : -1,
                        g_route_mac[0] != 0, 1);
}
/* Play a library list. The player builds the list itself (drop LIST_SONG_0 then
 * INSERT...SELECT FROM SONG WHERE <type filter>) then starts at the given
 * 1-based track. Every play sends the build frame (measured 0.1-1.0 s on the Disc): the old type-0 "play position
 * in current list" shortcut is gone because the player can replace its queue on its own (Play Through Folders)
 * and diskOS cannot prove which list is loaded. */
void ui_disarm_book_eoc(void);   /* fwd: defined with the sleep statics below (also in screens.h) */
static int g_book_single_mode = 0;  /* 1 while a book has forced Single play-mode; the next music play restores the user's configured mode */
static int g_book_music_mode = -1; /* music mode before Single, including the stock System default */
static uint32_t g_book_noadopt_until = 0;  /* after an explicit play, don't let book_tick adopt the (possibly still-reported) old book during the transition */
/* The list type of the player queue diskOS started, for Up Next's Play Through Folders note. The player reports no list
 * type, so diskOS remembers the type of its own 0100 build and trusts it only once the queue is PROVEN to be that build:
 * after the send, on an item change with confirmed metadata, LIST_SONG_0 must hold exactly the rows that list builds, in
 * the player's order, with the SONG_TYPE that build writes (mdb_queue_is_list; read from the DB, no extra player queries).
 * A track change alone proves nothing: the old queue can advance under a refused build, a song's id can become valid,
 * and an earlier build can start first (a later report is checked again). A snapshot match cannot tell two requests
 * apart that write the same SONG_TYPE (artist, artist+album and genre+album all write 2), so every send that may still
 * land adds its marker to `unresolved` (all bits for a builder whose marker is not verified), and a send whose marker an
 * earlier unresolved send could also have written is left unknown. Only a proven build (the newest send; the player
 * builds in order, so every older send has landed) clears it; a timeout proves nothing, and a receive reattach (a new
 * player generation) drops the displayed type and the pending proof but keeps the unresolved sends, since a send may
 * already have gone to the new /player. The pre-send read (mdb_queue_before_list) arms the proof only when the old queue
 * holds one known marker other than the requested one, so the old queue's own next-group rebuild (same type, same
 * marker) can never prove the request. If the queue already was that list before the send, a match proves nothing
 * either: the type is then kept only when it was already the established one. Once proven, the type is kept through track changes and the player's own next-group
 * moves (which keep the type), and dropped (0 = unknown) on a new player generation, any time playback is not plain local
 * (receiver, Cast/AirPlay, another source mode), or no proof within QSCOPE_CONFIRM_MS (the start monitor's own
 * unobserved-rebuild limit; checked before any evidence). A busy DB is tried again every QSCOPE_RETRY_MS. Types the DB
 * cannot prove (1, 4 folder: the player sorts it itself, 5, 6, 9) stay unknown, as does a queue diskOS did not start
 * (the player's boot resume, a fresh diskOS start). */
#define QSCOPE_CONFIRM_MS 15000
#define QSCOPE_RETRY_MS 500
static struct { int type, pending, tried; unsigned generation; uint64_t token; uint32_t at, tried_at, unresolved; char name[384]; } g_qscope;
/* The LIST_SONG_0.SONG_TYPE a V2.57 build of this list type writes (mq_player: 1 at 0x438980, 2 at 0x438c1c / 0x43975c /
 * 0x439950, 3 at 0x438ed8, 4 folder at 0x439cac (row writer 0x439a74, ?17), 5 at 0x439504, 6 at 0x439370, 10 at
 * 0x439154, 11 at 0x4387c0), as a bit; any other type (9, 12, 13) is not verified and may have written anything. */
static uint32_t qscope_marker(int list_type){
    switch(list_type){
    case 1: case 3: case 4: case 5: case 6: case 10: case 11: return 1u << list_type;
    case 2: case 7: case 8: return 1u << 2;
    default: return 0xFFFFFFFFu;
    }
}
static void qscope_forget(void){ g_qscope.type = 0; g_qscope.pending = 0; }
/* was_list = mdb_queue_before_list(list_type, name) read just BEFORE the send (1 = the queue already was that list). */
static void qscope_sent(int list_type, const char *name, int was_list, const track_state_t *pre, uint32_t now){
    if(pre->player_generation != g_qscope.generation) qscope_forget();
    g_qscope.generation = pre->player_generation;
    uint32_t earlier = g_qscope.unresolved, mark = qscope_marker(list_type);
    g_qscope.unresolved = earlier | mark;
    g_qscope.pending = 0;
    if(earlier & mark){ g_qscope.type = 0; return; }   /* an earlier send could still write these same rows: unknown */
    int kept = was_list == 1 && g_qscope.type == list_type;
    if(!kept) g_qscope.type = 0;
    if(kept || was_list != 0 || !name || strlen(name) >= sizeof g_qscope.name) return;
    snprintf(g_qscope.name, sizeof g_qscope.name, "%s", name);
    g_qscope.pending = list_type; g_qscope.tried = 0;
    g_qscope.token = pre->playback_token; g_qscope.at = now;
}
static void qscope_observe(const track_state_t *st, int local, uint32_t now){
    if(st->player_generation != g_qscope.generation){
        qscope_forget();
        g_qscope.generation = st->player_generation;
        return;
    }
    if(!local){ qscope_forget(); return; }
    if(!g_qscope.pending) return;
    if(now - g_qscope.at >= QSCOPE_CONFIRM_MS){ g_qscope.pending = 0; return; }
    if(st->playback_token == g_qscope.token || !st->have_track || !st->player_confirmed) return;
    if(g_qscope.tried && now - g_qscope.tried_at < QSCOPE_RETRY_MS) return;
    g_qscope.tried = 1; g_qscope.tried_at = now;
    int m = mdb_queue_is_list(g_qscope.pending, g_qscope.name);
    if(m == 1){ g_qscope.type = g_qscope.pending; g_qscope.pending = 0; g_qscope.unresolved = 0; }   /* the newest send landed */
    else if(m == 0){ g_qscope.token = st->playback_token; g_qscope.tried = 0; }   /* not this build (yet): wait for the next item */
}
int ui_queue_list_type(void){ return g_qscope.type; }
/* build_idx: the 0100 start index sent when the list is rebuilt; -1 uses
 * pos1 - 1, and a value below -1 requests the stock first-playable folder start. */
/* Returns 1 if sent, 0 if refused or failed, and IPC_FOLDER_STALE for a stale folder slot. */
static int ui_play_list_ex(int list_type, const char *name, int pos1, int build_idx){
    if(cast_on() && build_idx < 0 && cast_list_type(list_type)) return cast_select_list(list_type, name, pos1, 0);   /* Cast 14e2 */
    if(local_start_refuse()) return 0;   /* Cast 14a: first, before any other check, write or frame */
    if(modes_output_busy()){ ui_toast("Switching output - try again"); return 0; }   /* an output switch (0666 re-init) is in flight or recovering */
    if(!ui_local_playback_allowed()){ ui_toast("Return to local playback first"); return 0; }
    if(!name) name = "";
    if(strlen(name) > IPC_FOLDER_DIR_MAX){ ui_toast("Couldn't play that list"); return 0; }
    /* A music list play (not a custom playlist, type 5) makes the stock player build its queue from the
     * UNFILTERED SONG table. If a .m4b hasn't migrated out yet, it would leak into that queue - so ensure
     * migration first, and refuse the play (rather than queue a book) if it still can't complete. */
    if(list_type != 5 && !books_ensure_migrated()){ ui_toast("Library is finishing setup - try again"); return 0; }
    ui_cancel_book_resume();   /* a new list play supersedes any pending audiobook resume seek */
    ui_disarm_book_eoc();      /* explicit navigation disarms any end-of-chapter sleep (so a later path change can only be an auto-rollover) */
    g_book_noadopt_until = lv_tick_get() + 4000;   /* the player may still report the OLD book while this play loads -> don't adopt it */
    if(list_type != 5 && g_book_single_mode){   /* leaving book playback for music -> restore the user's play-mode (a book forced Single) */
        int mode = cfg_get_int("work_mode", -1);
        if(mode < 0 || mode > 4) mode = g_book_music_mode >= 0 ? g_book_music_mode : 0;
        if(send_play_mode(mode) == 0) g_book_single_mode = 0;
    }
    if(pos1 < 1) pos1 = 1;
    char f[420];
    int sent = 0;
    ui_note_transport_sent();
    /* V2.40 local-play preamble (live-confirmed on device 2026-09-01). The player's mode-control
     * thread drifts the output route to BT (out_dev=2) and resets the work-mode to NULL when idle,
     * so a play from stopped fails: it hangs ~15s trying to open a BT PCM ("Failed to get BT device
     * MAC"), or reports "work mode NULL". Re-assert the stock local-play preamble TIGHT before the
     * play command - local output route, then LOCALPLAYER work-mode - exactly as stock mq_ui does on
     * a local-play transition (the player processes /player frames serially, so 0666's close_player
     * runs, 0657 re-sets the mode, then 0100 plays with output=local + mode=LOCALPLAYER). Gated:
     * v2.40 only (V2.09/V2.28 don't drift, and 0666's close_player could disturb their working path);
     * Local source + analog output only (never a BT A2DP route); and only while STOPPED (an active
     * track-jump already has the route+mode correct, and 0666 would gap the audio). */
    /* Not while a previous play is still starting (g_playing lags the stream by seconds): 0666 releases the local
     * output under it (seen live). Only the idle / long-gap case needs the preamble. */
    int recent_play = play_recent();
    if(fw_needs_localplayer_init() && ui_get_source_mode() == 0 && !g_route_mac[0] && !g_playing && !recent_play){
        modes_local_init(0);   /* preamble for Internal/SPDIF; the USB watcher owns host entry */
    }
    {   /* always rebuild: the player's queue can change under us (Play Through Folders), so no type-0 shortcut */
        int datalen = 8 + (int)strlen(name);          /* f1(4)+f2(4)+name */
        int folder_first = list_type == 4 && build_idx < -1;
        if (folder_first)
            snprintf(f, sizeof f, "0101%04X0004%s", datalen + 4, name);
        else
            snprintf(f, sizeof f, "0100%04X%04X%04X%s",
                     8 + datalen, (build_idx >= 0 ? build_idx : pos1-1) & 0xFFFF, list_type & 0xFFFF, name);
        track_state_t cur; ipc_get_state(&cur);   /* snapshot BEFORE the send: the player's reply may already update the state */
        int was_list = mdb_queue_before_list(list_type, name);   /* the queue before the send (Up Next's Play Through Folders proof) */
        int rc = ipc_send_cmd(f);
        if (list_type == 4 && !folder_first && rc == IPC_FOLDER_STALE)
            return IPC_FOLDER_STALE;
        if(rc == IPC_FILES_STALE){
            ui_toast("Library busy - try again");
            return 0;
        }
        if (rc == 0) {
            sent = 1;
            play_note_sent();
            qscope_sent(list_type, name, was_list, &cur, lv_tick_get());   /* the queue is being replaced: its type is unknown until the player moves */
            fprintf(stderr,"play(build) type=%d pos=%d name='%s' -> %s\n", list_type, pos1, name, f);
            /* rebuild can take seconds - acknowledge + arm completion/timeout.
             * Capture the current track path so we clear only on a REAL track change
             * (a1 position frames from the old track must not falsely clear it). */
            play_request_arm(&cur, g_playing);   /* cur and g_playing are the pre-send state */
            ui_toast("Starting...");
        } else {
            ui_toast("Couldn't start playback");
        }
    }
    fflush(stderr);
    return sent;
}
int ui_play_list(int type, const char *name, int pos1)
{
    return ui_play_list_ex(type, name, pos1, -1) > 0;
}

int ui_play_folder_track(const char *dir, int id)
{
    return ui_play_list_ex(4, dir, id, -1);
}

int ui_play_folder_all(const char *dir)
{
    if (!fw_folder_play_all_supported() || !ipc_folder_dir_valid(dir)) {
        if (fw_folder_play_all_held()) ui_toast("Folder Play All is not available on this firmware");   /* held: nothing retries */
        else ui_toast("Folder queue unavailable - try again");
        return 0;
    }
    return ui_play_list_ex(4, dir, 1, -2);
}
/* V2.57 favourites: play stock's type-6 queue from the favourite at 1-based row pos1 of the stock-ordered list
 * (mdb_favorites stock_order), whose MY_LOVE.ID is love_id. The build starts at that ID (the player's contract);
 * a jump inside the loaded favourites queue uses the row. */
int ui_play_favorite(int love_id, int pos1){
    if(cast_on()) return cast_select_favorite(love_id);   /* Cast 14e2 */
    if(local_start_refuse()) return 0;   /* Cast 14a */
    if(love_id <= 0 || pos1 < 1){ ui_toast("Couldn't find that song"); return 0; }
    /* prove this exact track starts before caching scope; a row gone since the list filled would only be refused */
    char lpath[TRACK_PATH_MAX];
    if(!mdb_love_path(love_id, lpath, sizeof lpath)){ ui_toast("Couldn't find that song"); return 0; }
    return ui_play_list_ex(6, "", pos1, love_id);
}
/* Play a custom playlist (list_type 5) by its id, from 1-based track pos. */
static int ui_reserved_slot_refuse(void){
    if(ipc_reserved_slot_ready()) return 0;
    ui_toast("Queue is updating - try again");
    return 1;
}

int ui_play_playlist(long pid, int pos){
    if(cast_on()) return cast_select_playlist(pid, pos);   /* Cast 14g: the playlist's own rows, no reserved slot, no 0102/0657/0666/0100 */
    if(local_start_refuse()) return 0;   /* Cast 14a: still guards a Cast session whose worker is not up: before the reserved-slot DB write, 0102 and 0657 below */
    /* diskOS's type-5 play always resolves to seq 0, so passing the playlist id as the name never
     * targeted that playlist (and, once the book slot exists, it played the BOOK). Instead copy the
     * playlist into the reserved slot and play seq 0 - isolated, and it finally plays the right list.
     * The caller (playlistview) has already set the music play-mode via ui_set_workmode, so this is
     * NOT Single. */
    if(ui_reserved_slot_refuse()) return 0;
    int n = mdb_reserved_slot_set_playlist(pid);
    if(n <= 0){ ui_toast("Couldn't prepare playlist - try again"); return 0; }
    g_book_single_mode = 0;                                 /* not a book */
    send_play_mode(cfg_get_int("work_mode", 0));  /* set the music play-mode explicitly - a song-row tap in a playlist does not, and a prior book left Single */
    if(ui_get_source_mode() == 0 && !g_route_mac[0]) ipc_send_cmd("0657000C0008");  /* local work-mode: a type-5 play from an idle player needs it (same as a book) */
    if(pos < 1) pos = 1;
    int ppos = mdb_reserved_slot_player_pos(pid, pos);      /* the tapped row in the player's read of the slot */
    if(ppos < 1){ ui_toast("Couldn't find that song"); return 0; }   /* never start a guessed, possibly different song */
    pos = ppos;
    return ui_play_list(5, "", pos);                        /* seq 0 = reserved slot, now the playlist */
}
static int cast_select_playlist_occurrence(long pid, long long occurrence);
/* Copy the playlist and resolve the tapped membership in one transaction.
 * Refuse if the membership is gone or its slot position cannot be resolved. */
int ui_play_playlist_occurrence(long pid, long long occurrence){
    if(cast_on()) return cast_select_playlist_occurrence(pid, occurrence);
    if(local_start_refuse()) return 0;   /* Cast 14a: before the reserved-slot DB write, 0102 and 0657 below */
    if(ui_reserved_slot_refuse()) return 0;
    int start = mdb_reserved_slot_start_playlist(pid, occurrence);
    if(start <= 0){ ui_toast("Couldn't find that song"); return 0; }   /* never start a guessed, possibly different song */
    g_book_single_mode = 0;                                 /* not a book */
    send_play_mode(cfg_get_int("work_mode", 0));            /* as ui_play_playlist: a song-row tap sets no play-mode itself */
    if(ui_get_source_mode() == 0 && !g_route_mac[0]) ipc_send_cmd("0657000C0008");  /* local work-mode, as ui_play_playlist */
    return ui_play_list(5, "", start);                      /* seq 0 = reserved slot, now the playlist */
}
/* Up Next: play the row of the CURRENT queue whose LIST_SONG_0 ID is base_id. A type-0 jump: no rebuild, so the loaded
 * scope stays valid. The player plays base ID START+1 in every mode (non-shuffle probes that ID; shuffle looks up the
 * LIST_SONG_3 row whose POS_ID is that ID), so START is the row ID minus one, never the row's position: the two differ
 * once the queue has a gap in its IDs (the player prunes an un-loved favourites row). Callers pass an ID just validated
 * against the live queue (mdb_queue_row_valid). Refused while a rebuild is pending (the list being jumped in may not
 * be the one on screen). Same local-play preamble rule as ui_play_list. */
int ui_queue_jump(int base_id){
    if(local_start_refuse()) return -1;   /* Cast 14a: before modes_local_init and the 0100 jump. Up Next while casting never gets here (14f: upnext.c posts a JUMP with cw_jump); this stays the guard against local audio on top of the receiver */
    if(modes_output_busy()){ ui_toast("Switching output - try again"); return -1; }
    if(!ui_local_playback_allowed()){ ui_toast("Return to local playback first"); return -1; }
    if(g_play_pending){ ui_toast("Queue is updating - try again"); return -1; }
    if(base_id < 1 || base_id - 1 > 0xFFFF) return -ERANGE;
    ui_cancel_book_resume();
    ui_disarm_book_eoc();
    if(fw_needs_localplayer_init() && ui_get_source_mode() == 0 && !g_route_mac[0] && !g_playing && !play_recent()){
        modes_local_init(0);   /* preamble for Internal/SPDIF; the USB watcher owns host entry */
    }
    ui_note_transport_sent();
    char f[24]; snprintf(f, sizeof f, "0100%04X%04X0000", 16, (unsigned)(base_id - 1));
    int rc = ipc_send_cmd(f);
    if(rc == 0) play_note_sent();
    fprintf(stderr, "queue jump id=%d -> %s (rc=%d)\n", base_id, f, rc); fflush(stderr);
    return rc;
}
/* Play `song_id` through a play plan (mdb_album_plan / mdb_artist_plan / mdb_scope_album_plan / mdb_genre_plan): a stock
 * queue (type 2/3/7/8/10) when the plan found one that holds exactly the visible songs, else the exact reserved-slot queue (type 5), whose real order is adopted before
 * the position is taken. Returns 1 if a play was sent (0 when ui_play_list_ex refused it or the send failed). Never sends a position computed against a different list. */
int ui_play_plan(mdb_plan_t *plan, int song_id){
    /* every failure path toasts once (here or in ui_play_list_ex), so callers only return */
    if(!plan || !plan->ids || plan->count <= 0){ ui_toast("Couldn't play that list"); return 0; }
    if(cast_on()) return cast_select_plan(plan, song_id);   /* Cast 14e2: the plan's own ids, no reserved slot */
    if(plan->list_type == 5){
        if(local_start_refuse()) return 0;   /* Cast 14a: before the plan DB write, 0102 and 0657 (types 2/3/7 are refused in ui_play_list_ex) */
        if(ui_reserved_slot_refuse()) return 0;
        if(!mdb_plan_materialize(plan)){ ui_toast("Couldn't play that list"); return 0; }
        int pos = mdb_plan_pos(plan, song_id);
        if(pos < 1){ ui_toast("Couldn't find that song"); return 0; }
        g_book_single_mode = 0;
        send_play_mode(cfg_get_int("work_mode", 0));
        if(ui_get_source_mode() == 0 && !g_route_mac[0]) ipc_send_cmd("0657000C0008");
        return ui_play_list_ex(5, "", pos, -1);
    }
    if(plan->list_type != 2 && plan->list_type != 3 && plan->list_type != 7 && plan->list_type != 8 && plan->list_type != 10){ ui_toast("Couldn't play that list"); return 0; }
    int pos = mdb_plan_pos(plan, song_id);
    if(pos < 1){ ui_toast("Couldn't find that song"); return 0; }
    return ui_play_list_ex(plan->list_type, plan->name, pos, -1);
}
/* Favourite/unfavourite the CURRENT song (0104: 1=love -> MY_LOVE, 0=unlove). */
/* 14e2b: 0104 acts on the LOCAL player's current song, which is not the Cast track the Disc shows. The only id-based favourites write that exists is
 * mdb_unfavorite (remove by MY_LOVE.ID); there is no add (stock adds through 0104 only, nothing here inserts MY_LOVE rows), so a toggle cannot be done
 * by id. While Cast is the source it is refused and nothing is sent. A receiver source refuses too (0104 names the retained LOCAL song). */
int ui_set_favorite(int on){
    if(ui_receiver_in_use()){ ui_toast("Return to Local first"); return 0; }
    if(playback_source() != PB_SRC_LOCAL){ ui_toast("Return to local playback first"); return 0; }
    return ipc_send_cmd(on ? "0104000C0001" : "0104000C0000") == 0;
}
/* Song tap -> play the exact track.  Inside an album/artist/genre drill we use
 * that list as the context; from a flat list we fall back to the song's album
 * (else all-songs).  The 1-based position is computed with the player's own
 * ORDER BY so playback lands on the tapped song. */
/* A song tap: casting, the tapped id must be the one at the start index (cast_select_list); locally the position is enough. */
static int ui_play_list_tap(int lt, const char *name, int pos1, int tap_id){
    return cast_on() ? cast_select_list(lt, name, pos1, tap_id) : ui_play_list(lt, name, pos1);
}
static int on_song_play(int id){
    int lt = 0; char name[256] = "";
    /* Inside an album/artist/genre drill, play THAT list (so the playing
     * context - and shuffle/next - stays within what the user opened).  From a
     * flat list (Songs/Search/Favourites) play the WHOLE library so shuffle and
     * next/prev span the entire collection, not a single album.
     * NB: in the 0100 jump table, list_type 1 = all songs (rebuilds the full
     * LIST_SONG_0); type 0 is "resume current list" and does NOT rebuild. */
    if(!library_drill_context(&lt, name, sizeof name)){
        lt = 1; name[0] = 0;                       /* all songs (full library) */
    }
    if(lt == 2 && mdb_artist_mode()){              /* Artists by album artist: the player's queue only if it matches */
        mdb_plan_t plan; int ok = 0;
        if(mdb_artist_plan(name, &plan)){ ok = ui_play_plan(&plan, id); mdb_plan_free(&plan); }   /* ui_play_plan toasts its own failures */
        else ui_toast("Couldn't play that song");   /* never another scope: next/prev must stay in the group */
        return ok;
    }
    if(lt == 10){                                  /* a genre drill: exactly the songs it shows (split genres), or nothing */
        mdb_plan_t plan; int ok = 0;
        if(mdb_genre_plan(name, &plan)){ ok = ui_play_plan(&plan, id); mdb_plan_free(&plan); }
        else ui_toast("Couldn't play that song");
        return ok;
    }
    int pos = mdb_play_pos(id, lt, name);
    if(pos < 1 && lt != 1){
        /* the player's exact list (e.g. ARTIST='X') doesn't contain this song - happens
         * for a multi-artist track "A, X" shown under split artist X (the player can't
         * tokenise). Fall back to the all-songs list so the tap still plays it. */
        lt = 1; name[0] = 0;
        pos = mdb_play_pos(id, 1, "");
    }
    if(pos < 1){ ui_toast("Couldn't find that song"); return 0; }  /* don't fall back to track 1 */
    return ui_play_list_tap(lt, name, pos, id);
}
/* Files fallback: use the same exact queue as a CUE/ISO tap, with the songs of `folder` (a type-5 plan, reordered here) or,
 * without one that can be used, with just the selected library row. Returns as ui_play_folder_song. */
static int ui_play_files_path(const char *path, const mdb_cue_backing_t *backing, uint64_t listed_epoch, mdb_plan_t *folder){
    if(!path || !*path) return 0;
    uint64_t tap_epoch = ipc_library_epoch();
    if (scanner_active() || !ipc_files_play_current()) {
        ui_toast("Library busy - try again");
        return 0;
    }
    if(backing && listed_epoch != tap_epoch){ ui_toast("Library busy - try again"); return 0; }
    int id = backing ? mdb_cue_backing_id(path, backing) : mdb_song_id_by_path(path);
    if(id < 0){ ui_toast("Library busy - try again"); return 0; }
    if(id == 0){ ui_toast("Not in library"); return 0; }
    if(scanner_active() || ipc_library_epoch() != tap_epoch || !ipc_files_play_current()){
        ui_toast("Library busy - try again");
        return 0;
    }
    mdb_plan_t plan = {.list_type = 5, .count = 1, .ids = &id};
    if(cast_on()) return cast_select_plan(&plan, id);
    if(local_start_refuse()) return 0;
    if(modes_output_busy()){ ui_toast("Switching output - try again"); return 0; }
    if(!ui_local_playback_allowed()){ ui_toast("Return to local playback first"); return 0; }

    if(ui_reserved_slot_refuse()) return 0;
    int in_folder = folder && mdb_plan_pos(folder, id) && mdb_plan_materialize(folder);
    int ready = in_folder;
    if(!in_folder){
        plan.ids = malloc(sizeof *plan.ids);
        if(!plan.ids){ ui_toast("Couldn't play that list"); return 0; }
        plan.ids[0] = id;
        ready = mdb_plan_materialize(&plan);
        mdb_plan_free(&plan);
    }
    int current = backing ? mdb_cue_backing_id(path, backing) : mdb_song_id_by_path(path);
    if(current < 0 || scanner_active() || ipc_library_epoch() != tap_epoch){
        ui_toast("Library busy - try again");
        return 0;
    }
    if(current != id){ ui_toast("Couldn't find that song"); return 0; }
    if(!ready){ ui_toast("Couldn't play that list"); return 0; }
    if(g_book_single_mode){
        int mode = cfg_get_int("work_mode", -1);
        if(mode < 0 || mode > 4) mode = g_book_music_mode >= 0 ? g_book_music_mode : 0;
        if(send_play_mode(mode) == 0) g_book_single_mode = 0;
    }
    if(!g_playing && ui_get_source_mode() == 0 && !g_route_mac[0] && !fw_needs_localplayer_init())
        ipc_send_cmd("0657000C0008");
    if(!ui_play_list(5, "", in_folder ? mdb_plan_pos(folder, id) : 1)) return 0;
    return in_folder ? 2 : 1;
}

int ui_play_folder_song(const char *path, mdb_plan_t *folder){
    return ui_play_files_path(path, NULL, 0, folder);
}

int ui_play_song_by_path(const char *path){
    return ui_play_files_path(path, NULL, 0, NULL);
}

int ui_play_backing_track(const char *path, const mdb_cue_backing_t *backing, uint64_t listed_epoch){
    return ui_play_files_path(path, backing, listed_epoch, NULL);
}

/* ---- Audiobook playback session ---------------------------------------------------------------------
 * A "book session" is a DELIBERATE book play started from the Books screen via ui_play_book. Resume and
 * progress-checkpointing are gated on an active session, so a book incidentally pulled into a music
 * queue (Songs -> Play All builds its queue from the whole SONG table, which we can't filter) never has
 * its bookmark overwritten. A single ~400ms tick drives the state machine: it waits for the player to
 * actually load THIS book (not a blind delay), applies the resume seek once, then checkpoints at a ~10s
 * cadence and detects the end. Ending the session on any explicit track change keeps the last save. */
static char     g_book_sess[TRACK_PATH_MAX];        /* the book of the active session ("" = none) */
static long     g_book_resume_ms = -1;   /* resume position owed, or <=0 = none */
static int      g_book_resume_done;      /* 1 once resume is applied (or not needed) -> checkpoint may run */
static int      g_book_confirmed;        /* 1 once the player reports THIS book as the current track */
static uint32_t g_book_deadline;         /* give up waiting for the book to load by this tick */
static uint32_t g_book_last_save;        /* last checkpoint tick (throttles SD writes) */
static int      g_book_was_playing;      /* previous play state, to catch a pause->resume for smart rewind */
static uint32_t g_book_pause_tick;       /* when the book was paused (0 = not paused) */
static long     g_book_last_pos = -1;    /* last fresh position, to spot a loop/restart (big backward jump) */
static long     g_book_resume_target = 0; /* the position the resume seek aimed at (0 = none) */
static int      g_book_ckpt_ok = 0;      /* 1 once checkpointing is safe: resume seek CONFIRMED applied (a position at/after the target was observed), or no resume was owed, or the user took manual control. Gates the checkpoint so a sent-but-ignored resume seek can't save ~0 over a deep bookmark. */
static int book_session_active(void){ return g_book_sess[0] != 0; }   /* an audiobook is the active playback context */
int ui_book_active(void){ return g_book_sess[0] != 0; }   /* public: a book is the active context (Tune/Settings suppress the Play Mode change so it can't drop the book's Single mode) */
static uint32_t g_sleep_seek_guard;      /* hold the sleep pause off until this tick after a manual seek (play-state read can be transiently wrong) */

/* End the current book session (if any). Called on EVERY explicit playback change (new list play, next,
 * prev) so a queued resume can't seek a track the user switched away from, and checkpointing stops the
 * moment the book is no longer the deliberate context. Keeps whatever was last saved. */
void ui_cancel_book_resume(void){
    /* Final checkpoint before dropping the session: switching book/track/menu otherwise loses up to a
     * full ~10s throttle window of progress. Only when the position is confirmed and belongs to THIS
     * book (the player may already be loading the next track when this runs). */
    if(g_book_sess[0] && g_book_ckpt_ok){
        track_state_t s; ipc_get_state(&s);
        if(s.have_track && strcmp(s.path, g_book_sess) == 0 && s.position_ms > 0
           && (int32_t)(s.pos_seq - s.path_seq) > 0 &&
           !mdb_book_save(g_book_sess, g_book_sess, s.position_ms, 0))
            ui_toast("Couldn't save book position");
    }
    g_book_sess[0] = 0;
    g_book_resume_ms = -1;
    g_book_resume_done = 0;
    g_book_confirmed = 0;
    g_book_was_playing = 0;
    g_book_pause_tick = 0;
    g_book_last_pos = -1;
    g_book_resume_target = 0;
    g_book_ckpt_ok = 0;
}

/* The user dragged the seek ring: they now own the position, so drop the pending resume but keep the
 * session (we still checkpoint their new position). A confirmed orphaned book saves the target directly. */
/* Hold the sleep pause off briefly. Called on an on-screen transport tap so a manual play/pause can't
 * race the sleep check: the toggle we'd send could land on an already-flipped state and restart audio. */
void ui_defer_sleep(void){ g_sleep_seek_guard = lv_tick_get() + 2500; }   /* > the ~1600ms play-state inference grace + margin */

void ui_book_user_seeked(long target_ms){
    g_sleep_seek_guard = lv_tick_get() + 2500;   /* a seek can transiently look like "playing" for longer than the old 2000ms -> a sleep/EOC toggle in that window would START a paused book; match ui_defer_sleep's 2500ms (device-measure the real echo window to tune) */
    /* Gate on g_book_confirmed: only attribute a seek to the session book once the player CONFIRMS it is the
     * current track. During a book SWITCH, Now Playing can still report the OLD book for a beat; treating a
     * +30/-15 or ring seek in that window as the new book's would write the old position over the new book's
     * bookmark AND cancel its pending resume (blocker). Unconfirmed -> leave the pending resume intact. */
    if(!g_book_sess[0]){
        track_state_t s;
        unsigned gen;
        if(target_ms >= 0 && target_ms == g_user_seek_target && g_user_seek_state.have_track &&
           g_user_seek_state.player_confirmed && !g_user_seek_state.provisional &&
           ipc_confirmed_snapshot(&gen)){
            ipc_get_state(&s);
            if(s.have_track && s.player_confirmed && !s.provisional &&
               s.player_generation == gen && g_user_seek_state.player_generation == gen &&
               s.playback_token == g_user_seek_state.playback_token &&
               !strcmp(s.path, g_user_seek_state.path) && mdb_is_book_path(s.path) &&
               !mdb_book_save(s.path, s.path, target_ms, 0))
                ui_toast("Couldn't save book position - try again");
        }
        return;
    }
    if(g_book_sess[0] && g_book_confirmed){
        g_book_resume_ms = -1; g_book_resume_done = 1; g_book_pause_tick = 0;  /* a deliberate seek cancels any pending pause-rewind and puts the user in control */
        /* Persist the seek target to BOOK_PROGRESS IMMEDIATELY. A deliberate seek is the strongest bookmark
         * intent, and making it durable at once means a restart (player or UI) before the next ~10s
         * checkpoint resumes at exactly where the user seeked - not the pre-seek bookmark, and not undone by
         * the resume-aware adoption (which reads this saved value). target_ms is the clamped target the
         * caller actually sent, so it never depends on a post-seek position read. */
        if(target_ms >= 0){
            g_book_last_pos = target_ms;                        /* keep the loop/restart backward-jump baseline consistent with the new position */
            g_book_resume_target = target_ms;                   /* re-arm the confirmation gate: keep checkpoint/cancel-flush DISABLED until a real post-seek position reaches this target, so a stale pre-seek frame can't overwrite this seek's bookmark (the immediate save below already makes the target durable) */
            g_book_ckpt_ok = 0;
            if(!mdb_book_save(g_book_sess, g_book_sess, target_ms, 0))
                ui_toast("Couldn't save book position - try again");
        } else {
            g_book_ckpt_ok = 1;                                 /* no concrete target to confirm -> allow checkpointing */
        }
    }
}

/* Play an audiobook (v1: single-file .m4b) and resume at resume_ms (0 = start). */
int ui_play_book(const char *path, long resume_ms){
    if(local_start_refuse()) return 0;   /* Cast 14a (owner decision 77): audiobooks are refused while casting; before the slot write, 0657 and 0102 */
    if(modes_output_busy()){ ui_toast("Switching output - try again"); return 0; }
    if(!ui_local_playback_allowed()){ ui_toast("Return to local playback first"); return 0; }
    if(!path || !*path) return 0;
    /* The path must fit the 1023-byte decoded report limit so resume and checkpoint identities round-trip.
     * Reject early with feedback rather than start a book we can't track. */
    if(strlen(path) >= sizeof g_book_sess){ ui_toast("Path too long"); return 0; }
    /* ISOLATED playback: a book plays from a RESERVED custom-playlist slot (list_type 5, seq 0), never
     * the all-songs scope, so it can never share the music queue. Device-verified 2026-09-18: the player
     * reads the reserved slot's membership AND registry fresh on each play (no mq_player restart), a
     * member with no SONG row still decodes, and Single play-mode stops cleanly at the book's end without
     * rolling into the stale alternate buffer. Set the slot to this book, force Single mode (transient -
     * the next music play restores the user's mode via play_list_mode), then play seq 0. */
    if(ui_reserved_slot_refuse()) return 0;
    if(!mdb_reserved_slot_set(path)){ ui_toast("Couldn't start book"); return 0; }
    /* A type-5 play from an idle player can leave the work-mode NULL (player logs NO_WORK_MODE and never
     * starts). Re-assert the local-play route + work-mode first - device-verified this is what a book
     * play needs; ui_play_list's own preamble is gated to V2.40, but a book must start on V2.09/V2.28 too.
     * Local analog route only (never a BT A2DP path). */
    if(ui_get_source_mode() == 0 && !g_route_mac[0]){
        ipc_send_cmd("0657000C0008");                      /* LOCALPLAYER work-mode (fixes NO_WORK_MODE). NOT 0666:
                                                            * we're already on the local route (gated above), and a
                                                            * redundant out_dev re-init pauses the stream ~1.5s in. */
    }
    if(!g_book_single_mode) g_book_music_mode = ui_play_mode_now();
    if(send_play_mode(4) != 0){ ui_toast("Couldn't start book"); return 0; }   /* Single play-mode is REQUIRED for clean EOF isolation; if it can't be set, don't start the book unguarded */
    g_book_single_mode = 1;                                 /* remember to restore the music mode on the next music play */
    if(!ui_play_list(5, "", 1)) return 0;                   /* frame 0100001000000005 -> reserved slot (seq 0): an isolated 1-item queue; not sent -> no session */
    g_play_pending = 0;                                     /* a book owns its own load-confirmation via the book session (book_tick's deadline), not the music-scope playback-start monitor - which false-fires when re-tapping the already-current book (path unchanged) */
    /* Arm the session AFTER the play call: ui_play_list clears the session, so setting it here makes
     * THIS book the active context. */
    snprintf(g_book_sess, sizeof g_book_sess, "%s", path);
    g_book_resume_ms   = (resume_ms > 1000) ? resume_ms : 0;
    g_book_resume_done = (g_book_resume_ms > 0) ? 0 : 1;
    g_book_resume_target = g_book_resume_ms;                 /* checkpointing waits until a position confirms the seek reached here */
    g_book_ckpt_ok     = (g_book_resume_ms > 0) ? 0 : 1;     /* no resume owed -> checkpoint immediately */
    g_book_confirmed   = 0;
    g_book_deadline    = lv_tick_get() + 15000;             /* never loads in 15s -> give up (nothing was checkpointed) */
    g_book_last_save   = lv_tick_get();
    return 1;
}

static int book_track_evidence(unsigned *gen){
    if(!ipc_confirmed_snapshot(gen)) return 0;
    track_state_t st; ipc_get_state(&st);
    return st.have_track && st.player_confirmed && !st.provisional && st.player_generation == *gen;
}

/* ~400ms: confirm the book loaded, apply resume once, then checkpoint + detect finish. */
static void book_tick(lv_timer_t *t){
    (void)t;
    if(!ui_local_playback_allowed()) return;
    unsigned gen;
    if(!book_track_evidence(&gen)){
        if(g_book_sess[0]){
            track_state_t st; ipc_get_state(&st);
            int expired = !g_book_confirmed &&
                (int32_t)(lv_tick_get() - g_book_deadline) >= 0;
            int ended = g_book_confirmed && ipc_confirmed_snapshot(&gen) &&
                st.player_generation == gen && !st.have_track;
            if(expired || ended){
                g_book_ckpt_ok = 0;
                ui_cancel_book_resume();
            }
        }
        return;
    }
    if(!g_book_sess[0]){
        /* Adopt an orphaned book: after a UI-only restart the player still plays the book but our
         * session was lost, so checkpointing stops. If a book is the current track, re-establish the
         * session (no resume - it's already positioned; checkpoint immediately) and re-assert Single. */
        if(DISKOS_AUDIOBOOKS && lv_tick_get() >= g_book_noadopt_until){
            track_state_t s; ipc_get_state(&s);
            if(s.have_track && mdb_is_book_path(s.path) && ui_is_playing()){   /* only a genuinely-PLAYING book (post-restart), not a transition or an ended/stopped book */
                long cur = (s.position_ms < 0) ? 0 : s.position_ms;
                long saved = 0;
                int have_bm = mdb_book_progress(s.path, NULL, 0, &saved, NULL, NULL);   /* 1=bookmark, 0=none, -1=read error */
                if(have_bm < 0) return;   /* a DB read error (BUSY/IOERR): don't adopt yet - adopting now could enable checkpointing a shallow position over an unread deep bookmark. Retry next tick. */
                if(ipc_send_automatic("0102000C0004", gen) != 0) return;
                snprintf(g_book_sess, sizeof g_book_sess, "%s", s.path);
                g_book_confirmed = 1; g_book_single_mode = 1;
                g_book_was_playing = 1; g_book_pause_tick = 0;
                g_book_last_save = lv_tick_get();
                /* RESUME-AWARE adoption: if a saved bookmark is much DEEPER than where playback currently is
                 * (a restarted/reattached player can be replaying from ~0, or a resume seek may never have
                 * taken), the shallow current position is NOT authoritative - set up a resume to the bookmark
                 * and gate checkpointing, so book_tick re-seeks there instead of saving the shallow position
                 * over the deep bookmark. (35s margin matches the loop/restart backward-jump guard.) When the
                 * saved bookmark is at/behind the current position, adopt normally and checkpoint from here. */
                if(have_bm == 1 && saved > cur + 35000){
                    g_book_resume_ms = saved; g_book_resume_done = 0; g_book_resume_target = saved;
                    g_book_ckpt_ok = 0; g_book_last_pos = -1;
                } else {
                    g_book_resume_ms = 0; g_book_resume_done = 1; g_book_resume_target = 0;
                    g_book_ckpt_ok = 1; g_book_last_pos = cur;
                }
            }
        }
        return;                                            /* nothing to do this tick (adopted next tick) */
    }
    track_state_t st; ipc_get_state(&st);
    uint32_t now = lv_tick_get();
    int past_deadline = (int32_t)(now - g_book_deadline) >= 0;
    int is_ours = (st.path[0] && strcmp(st.path, g_book_sess) == 0);
    if(!is_ours){
        if(g_book_confirmed){ ui_cancel_book_resume(); return; }   /* was playing the book, now a different track -> session over */
        if(past_deadline) ui_cancel_book_resume();                 /* never loaded -> give up (no corruption: checkpoint was gated) */
        return;                                             /* still waiting for the player to load it */
    }
    if(!g_book_confirmed){ g_book_confirmed = 1; return; }  /* one grace tick before acting on the freshly-matched track */
    if(!g_book_resume_done){
        if(g_book_resume_ms > 0){
            if(st.duration_ms <= 0 && !past_deadline) return;   /* wait for metadata (ready to seek); after the deadline try anyway */
            long rt = g_book_resume_ms;
            if(st.duration_ms > 0 && rt > st.duration_ms - 2000){ rt = st.duration_ms - 2000; if(rt < 0) rt = 0; }  /* clamp: a replaced/shorter book must not get an out-of-range seek */
            g_book_resume_target = rt;                          /* checkpointing waits until a position confirms the (clamped) target */
            if(route_seek(rt, 1, gen) != 0) return;                     /* send failed -> retry next tick, stay PENDING (never mark done without a successful seek, or checkpoint could save ~0 over the bookmark) */
        }
        g_book_resume_done = 1;
        g_book_last_save = now;                             /* first checkpoint ~10s from now, after the seek settles */
        g_book_was_playing = ui_is_playing();
        return;
    }
    /* Smart rewind across an in-session pause: when the book resumes, back up by how long it was paused
     * so the narrator re-finishes the half-heard sentence. Uses the reported position directly (valid
     * whether or not the freshness gate below passes). */
    {
        int np = ui_is_playing();
        if(g_book_was_playing && !np){ g_book_pause_tick = now; }                 /* just paused */
        else if(!g_book_was_playing && np && g_book_pause_tick){                  /* just resumed */
            long rw = ui_smart_rewind_ms((long)(lv_tick_elaps(g_book_pause_tick) / 1000u));  /* unsigned divide: no negative on a very long pause */
            if(rw > 0){ long t = st.position_ms - rw; if(t < 0) t = 0; if(route_seek(t, 1, gen) != 0) return; }
            g_book_pause_tick = 0;
        }
        g_book_was_playing = np;
    }
    /* (No auto "mark finished" at EOF: ui_is_playing() can't distinguish a natural end from a user pause
     * near the end, so any heuristic false-marks a paused book complete. The book stops cleanly at EOF
     * (Single mode); a re-tap simply resumes near the end. An explicit Restart/Mark-finished control is
     * the correct way to reset a completed book - future work.) */
    /* Only trust a position reported AFTER this track's path change: a stale position frame from the
     * previous track must never be saved under this book (blocker #2). Wrap-safe signed compare so a
     * counter rollover can't flip the freshness test. */
    if((int32_t)(st.pos_seq - st.path_seq) <= 0) return;   /* not a position reported for THIS track yet -> wait */
    /* Loop/restart guard: in an isolated 1-item scope the book repeats itself at the end under some play
     * modes, and a physical next restarts it - either way the position jumps back toward 0. Saving that
     * over the near-end bookmark would corrupt it. A big backward jump that is NOT a user seek means the
     * instance restarted, so end the session and let the last in-range checkpoint stand. (35s > the max
     * smart-rewind of 30s, so a rewind never trips it.) A legitimate seek to chapter 0 is a user seek, so
     * it's guarded; the baseline must still track fresh zero positions or the next real position would
     * falsely look like a huge backward jump. */
    int seek_guarded = lv_tick_get() < g_sleep_seek_guard;
    if(!seek_guarded && g_book_last_pos >= 0 && st.position_ms < g_book_last_pos - 35000){
        g_book_ckpt_ok = 0;   /* this is a bookmark-PROTECTION cancel (loop/restart) - do NOT let the cancel-flush save the bad position */
        ui_cancel_book_resume();
        return;
    }
    g_book_last_pos = st.position_ms;   /* fresh position (0 included) -> keep the baseline current, even while seek-guarded */
    if(st.position_ms <= 0) return;     /* don't checkpoint a zero position (start of book) */
    /* A book's own position can never exceed its duration. If it does, the book ended and playback has
     * bled into the NEXT queue item (v1 plays a book in the all-songs scope) while the path frame for
     * that item hasn't landed yet - saving that overflowing position under this book would corrupt the
     * bookmark. End the session; the last in-range checkpoint stands. (The real cure is an isolated
     * single-book scope so a book never auto-advances into music.) */
    if(st.duration_ms > 0 && st.position_ms > st.duration_ms + 2000){ g_book_ckpt_ok = 0; ui_cancel_book_resume(); return; }   /* overflow into the next item -> protect the bookmark; don't flush the bad position */
    /* Resume/seek-confirmation gate: don't checkpoint until a fresh position NEAR the target is seen -
     * within a window from EITHER side, so a stale PRE-seek position can't falsely confirm. A forward
     * target's stale position sits below it; a BACKWARD seek's stale position sits above it (a >=target
     * test would wrongly confirm that one and let the cancel-flush overwrite the just-saved bookmark). A
     * deep bookmark whose seek was sent-but-ignored keeps the position far from the target, so it never
     * confirms and the bookmark is preserved; once a real post-seek position lands in the window it latches. */
    if(!g_book_ckpt_ok){
        if(labs(st.position_ms - g_book_resume_target) <= 3000) g_book_ckpt_ok = 1;
        else return;
    }
    if(!ui_is_playing()) return;                            /* paused (not EOF - that's handled before the freshness gate): don't refresh the bookmark timestamp, keeps idle time accurate for the reopen rewind */
    if((int32_t)(now - g_book_last_save) < 10000) return;   /* throttle SD writes to ~10s */
    /* v1 does NOT auto-mark completion: its ~3s window races the track-advance that ends the session
     * and a UI stall can skip it, so a book simply resumes where it stopped (the user can seek back).
     * The COMPLETED column stays for a future explicit "mark finished" control - books.c already treats
     * completed as start-from-zero. */
    if(mdb_book_save(g_book_sess, g_book_sess, st.position_ms, 0) == 0) return;   /* write failed -> retry next tick, don't advance the throttle (else the bookmark is silently dropped for ~10s) */
    g_book_last_save = now;
}

/* Search result tap: ALWAYS play in the all-songs scope. Search spans the whole
 * library and must not inherit a stale Library album/artist/genre drill context. */
static int on_search_play(int id){
    int pos = mdb_play_pos(id, 1, "");          /* lt=1 = full library */
    if(pos < 1){ ui_toast("Couldn't find that song"); return 0; }
    return ui_play_list_tap(1, "", pos, id);
}
/* LOCAL play-mode setter = command 0102 (class 1): 0102 000C <mode 4hex>.
 * GROUND TRUTH captured 2026-06-25 by strace'ing the stock UI's mq_timedsend
 * while tapping its play-mode control (see COMMAND_MAP.md). Stock cycles 5
 * modes 0..4: 0=Sequential, 1=Shuffle, 2=Repeat One, 3=Repeat All, 4=Single.
 * (This replaces the WRONG 0657, which is the audio SOURCE switch and could
 * wedge the device.) Casting reaches the Cast cursor only, never a 0102 (Cast 14e2); a refused local start sends
 * nothing and keeps the saved mode (Cast 14a). The mode is saved here so cfg is the single source of truth: every
 * play path that sets the mode (Playlist Play/Shuffle, Library long-press, NP toggle, Settings, Tune) goes through
 * here. Settings has already saved it (already_saved) and puts the old value back when this returns nonzero. */
static int set_workmode(int mode, int already_saved){
    if(ui_receiver_in_use()){ ui_toast("Return to Local first"); return -1; }
    if(mode < 0 || mode > 4) mode = 0;
    if(cast_on()){
        if(cast_set_mode(mode) != 0) return -1;
        if(!already_saved) cfg_set_int("work_mode", mode);
        return 0;
    }
    if(local_start_refuse()) return -1;
    if(!already_saved) cfg_set_int("work_mode", mode);
    return send_play_mode(mode);
}

void ui_set_workmode(int mode){ (void)set_workmode(mode, 0); }
int ui_apply_saved_workmode(int mode){ return set_workmode(mode, 1); }
/* The play mode for an in-order start (Play All, hold an album / artist / genre, the cover flow's play, a playlist's Play):
 * the saved Play Mode, so Repeat All, Repeat One and Single stay as the user set them (stock keeps its one saved mode for
 * every list it starts). Only Shuffle becomes Sequential, because these starts are the in-order choice next to Shuffle. */
int ui_inorder_mode(void){
    int m = cfg_get_int("work_mode", 0);
    return (m < 0 || m > 4 || m == 1) ? 0 : m;
}

/* sleep timer: when armed, pause playback once the interval elapses (duration mode) or once the
 * current chapter ends (end-of-chapter mode, for audiobooks). The two modes are mutually exclusive. */
static uint32_t g_sleep_start=0, g_sleep_ms=0;
static int g_sleep_off;   /* 1 = the timer asked for a shutdown; 2 = it was refused or cancelled: pause instead */
#ifdef DISKOS_TEST_BT_PREPARE
static int bt_prepare_sleep_due(void){ return g_sleep_ms && lv_tick_elaps(g_sleep_start) >= g_sleep_ms; }
#endif
static long     g_sleep_eoc = -1;        /* >=0 = pause when the book position reaches this ms */
static char     g_sleep_eoc_path[TRACK_PATH_MAX];   /* the book the EOC target belongs to (disarm if the track changes) */
static long     g_sleep_eoc_lastpos = -1; /* last position seen on the EOC book: if the track rolls over while this was near the target, the chapter completed -> fulfil the sleep instead of just disarming */
static int      g_sleep_eoc_atend = 0;    /* 1 iff the EOC target is the book's FILE END (last / chapterless chapter). Only then can a track rollover fulfil the sleep; a mid-book chapter target is always reached on-path, so a path change there is the user navigating away, never a rollover. */
/* Disarm any armed end-of-chapter sleep. Called on every EXPLICIT navigation (ui_play_list, and the
 * quick-settings next/prev) so that a still-armed EOC seen at a later path change can only be an
 * AUTOMATIC rollover, never user navigation. */
void ui_disarm_book_eoc(void){ g_sleep_eoc = -1; g_sleep_eoc_lastpos = -1; g_sleep_eoc_atend = 0; }
/* g_sleep_seek_guard is declared up near the book-session statics (used by ui_book_user_seeked). */
void ui_set_sleep_timer(int minutes){
    ui_disarm_book_eoc();
    g_sleep_off = 0;
    if(minutes>0){ g_sleep_start=lv_tick_get(); g_sleep_ms=(uint32_t)minutes*60000u; }
    else g_sleep_ms=0;
}
/* Smart-rewind: how far to back up when resuming a book, by how long it sat idle. The longer since you
 * last listened, the more context you've lost, so the narrator re-finishes the sentence you half-heard. */
long ui_smart_rewind_ms(long idle_seconds){
    if(idle_seconds < 30)    return 0;       /* momentary -> exact spot */
    if(idle_seconds < 1800)  return 8000;    /* under 30 min -> a sentence */
    if(idle_seconds < 28800) return 18000;   /* under 8 h -> a little more */
    return 30000;                            /* overnight+ -> a cold-start recap */
}

/* Arm end-of-chapter sleep for a specific book: pause when THAT book's position reaches target_ms. */
void ui_set_sleep_eoc(long target_ms, const char *path, int at_book_end){
    g_sleep_ms = 0;
    g_sleep_eoc_lastpos = -1;
    if(target_ms > 0 && path && path[0]){ g_sleep_eoc = target_ms; g_sleep_eoc_atend = at_book_end ? 1 : 0; snprintf(g_sleep_eoc_path, sizeof g_sleep_eoc_path, "%s", path); }
    else { g_sleep_eoc = -1; g_sleep_eoc_atend = 0; }
}
/* Sleep state for the UI: 0 = off, 1 = duration (fills *secs_left), 2 = end-of-chapter. */
int ui_sleep_state(int *secs_left){
    if(g_sleep_ms){
        if(secs_left){ long r = (long)g_sleep_ms - (long)lv_tick_elaps(g_sleep_start); *secs_left = (int)((r>0?r:0)/1000); }
        return 1;
    }
    return g_sleep_eoc >= 0 ? 2 : 0;
}

/* apps: tapping an app row sets a pending exec; the main loop runs it between
 * frames so LVGL isn't mid-render. While the app runs we block in waitpid (so
 * diskOS draws nothing and the app owns fb0 + touch); on exit we force a full
 * redraw. mq_player keeps playing throughout. */
static char g_app_exec[320];
static int  g_app_pending = 0;
void app_launch(const char *exec){ snprintf(g_app_exec, sizeof g_app_exec, "%s", exec); g_app_pending = 1; }
/* Live Vol-Up pin level; 1 = held. Same register map as the boot override (x2000 pinctrl, GPB PxPIN,
 * bit 13, active low) - the input layer is unusable here because the stock player grabs event0. */
/* Mapped ONCE and kept: re-opening and re-mapping /dev/mem five times a second is pure waste. NULL if
 * the mapping is unavailable, in which case the escape below is simply unavailable too (and says so). */
static volatile uint32_t *gpio_gpb_pin(void){
    static volatile uint32_t *pin = NULL;
    static int tried = 0;
    if(!tried){
        tried = 1;
        int mem = open("/dev/mem", O_RDONLY | O_SYNC);
        if(mem >= 0){
            void *map = mmap(NULL, 4096, PROT_READ, MAP_SHARED, mem, 0x10010000);
            if(map != MAP_FAILED) pin = (volatile uint32_t *)((char *)map + 0x100);
            close(mem);
        }
    }
    return pin;
}
static int volup_held(void){
    volatile uint32_t *pin = gpio_gpb_pin();
    return pin ? (((*pin >> 13) & 1u) ? 0 : 1) : 0;
}
static void app_run(const char *exec){
    /* preflight: a missing/non-executable app shouldn't blank the screen for nothing */
    if(access(exec, X_OK) != 0){
        lv_obj_invalidate(lv_screen_active()); frame_clock_refresh(true);
        ui_toast("Can't launch app");
        return;
    }
    if(!gpio_gpb_pin()) ui_toast("Note: hold-to-close is unavailable");   /* no silent loss of the escape */
    int failed = 0, killed = 0;
    pid_t pid = fork();
    if(pid == 0){
        setpgid(0, 0);                 /* own group so one kill takes any grandchildren too */
        execl(exec, exec, (char*)NULL);
        _exit(127);
    } else if(pid > 0){
        int status = 0;
        /* EACCES means the child already exec'd, which only happens after IT called setpgid - so the
         * group exists either way. Any other error means grouping genuinely failed. */
        int grouped = (setpgid(pid, pid) == 0 || errno == EACCES);
        /* The app owns the screen until it exits, so a HUNG app used to own it forever - taking Settings,
         * and with it the user's route back to the stock firmware, for the rest of the session. Wait
         * without a deadline (a long-running app is legitimate) but keep an escape: hold Vol-Up for ~3s
         * to force-close it. Measured as elapsed MONOTONIC time, not a count of loop iterations. */
        struct timespec t0 = {0,0}; int holding = 0;
        for(;;){
            pid_t w = waitpid(pid, &status, WNOHANG);
            if(w == pid) break;
            if(w < 0 && errno != EINTR){ failed = 1; break; }
            if(volup_held()){
                struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
                if(!holding){ holding = 1; t0 = now; }
                else if(now.tv_sec - t0.tv_sec >= 3){
                    if(grouped) kill(-pid, SIGKILL);   /* the app and anything it spawned */
                    kill(pid, SIGKILL);                /* and the app itself, in case grouping failed
                                                        * or it moved itself to another group */
                    for(int k = 0; k < 20; k++){       /* bounded reap: never block on a D-state child */
                        if(waitpid(pid, &status, WNOHANG) == pid) break;
                        usleep(100000);
                    }
                    killed = 1; break;
                }
            } else holding = 0;
            usleep(200000);
        }
        if(!failed && !killed && WIFEXITED(status) && WEXITSTATUS(status) == 127) failed = 1;  /* exec failed */
    } else {
        failed = 1;  /* fork failed */
    }
    /* reclaim the screen: invalidate everything and force an immediate redraw */
    lv_obj_invalidate(lv_screen_active());
    frame_clock_refresh(true);
    if(killed)      ui_toast("App force-closed");
    else if(failed) ui_toast("Launch failed");
}

/* An app from the card (cardapps.h) runs beside this loop, which goes on without drawing or acting on touch: playback,
 * the power key and the SD-safe shutdown keep working. g_app_pending is APP_OPEN meanwhile, which drops every touch. */
#define APP_OPEN 2
static void touch_return_from_app(void);
static int g_store_open;            /* the open app is the App Store (storelink.h) */
static int card_app_is(const char *exec){ const char *s = strrchr(exec, '/'); return !strcmp(exec, STORELINK_EXEC) || (s && !strcmp(s, "/app.json")); }
static int store_open(void){
    int fd = storelink_open(ctl_rot_get(), lv_color_to_u32(ui_current_accent()), g_screen_off);
    int r = fd < 0 ? CAPP_NO_START : capp_start_store(fd);
    if(fd >= 0) close(fd);
    if(r != CAPP_OK) storelink_close();
    g_store_open = r == CAPP_OK;
    return r;
}
/* The colours an app may use. The accent can follow the cover, so an open app is told of a change. */
static void app_colors(void){
    lv_color_t accent = ui_current_accent();
    const uint32_t rgb[CAPP_COLORS] = { theme_rgb(THEME_CLR_CANVAS), theme_rgb(THEME_CLR_SURFACE_RAISED), theme_rgb(THEME_CLR_TEXT_PRIMARY),
        theme_rgb(THEME_CLR_TEXT_MUTED), lv_color_to_u32(accent) & 0xFFFFFFu, lv_color_to_u32(theme_on_color(accent)) & 0xFFFFFFu };
    capp_colors(rgb);
}
static void card_app_open(const char *json){
    static capp_t a;
    int back = capp_bg_running(json);
    if(ui_theme_reload_pending()){ ui_toast("Try again."); return; }   /* the new UI would not know the app */
    int r, own_sound, store = !strcmp(json, STORELINK_EXEC);
    if(!store && !back && storelink_busy()){ ui_toast("SD card is busy - try again"); return; }
    int may = store || back ? APPST_OK : appst_may_open(json, &own_sound);
    if(may == APPST_STOPPED){ ui_toast("The store has stopped this app"); return; }
    if(store && !sd_io_allowed()){ ui_toast("SD card is not ready"); return; }
    capp_turn(ctl_rot_deg(ctl_rot_get()) / 90);
    app_colors();
    if(back){ r = capp_bg_show(json, lv_tick_get()); if(store && r == CAPP_OK) storelink_hide(0); }
    else if(store) r = store_open();
    else {
        r = may == APPST_OK ? capp_read(json, &a) : CAPP_BUSY;
        if(r == CAPP_OK && own_sound >= 0) a.silent = !own_sound;       /* its store knows */
        if(r == CAPP_OK) r = capp_start(&a, lv_tick_get());
    }
    if(r != CAPP_OK){
        fprintf(stderr, "app: not opened: %s\n", capp_reason(r));
        ui_toast(r == CAPP_HAS_SOUND ? "diskOS can't open apps with sound yet." : "Can't launch app");
        return;
    }
    fprintf(stderr, "app: opened\n");
    lv_display_t *d = lv_display_get_default();
    lv_inv_area(d, NULL);
    lv_display_enable_invalidation(d, 0);
    fbpan_lend(1);
    g_app_pending = APP_OPEN;
}
/* The player searches for devices from the moment it opens Bluetooth until it is told to stop; the stock UI does that when
 * its Bluetooth page closes. Nobody else does, so the radio kept searching for as long as Bluetooth was on. Told once per
 * player and once per open; diskOS searches with a client of its own (bt.c), which this does not touch. */
static void bt_search_stop_tick(void){
    static unsigned gen, opened; static int told; static uint32_t tried;
    unsigned g = ipc_generation(), o = ipc_bt_opened_seq();
    if((told && g == gen && o == opened) || !fw_bt_search_stop()) return;
    if(tried && lv_tick_elaps(tried) < 250) return;
    if(ipc_send_automatic("06b5000C0000", g) != 0){ tried = lv_tick_get(); return; }   /* not confirmed yet, or queue full */
    told = 1; gen = g; opened = o; tried = 0;
}
/* 1 = an app owns the panel. */
static int card_app_tick(void){
    if(capp_bg_tick(lv_tick_get())){
        if(g_store_open && !capp_store_open()){ g_store_open = 0; storelink_close(); }   /* it was behind another app */
        apps_reload();
    }
    power_set_hold(POWER_HOLD_APP, capp_bg_count() > 0);
    if(storelink_tick(lv_tick_get(), wifi_connectivity() != 0, g_screen_off)) apps_reload();
    if(g_store_open && (g_sd_quiesce || g_sd_phase != SD_LOCAL)) capp_end_card(lv_tick_get());
    if(g_app_pending != APP_OPEN && !capp_active()) return 0;
    int r = capp_tick(lv_tick_get());
    if(g_app_pending != APP_OPEN) return 0;
    if(r == CAPP_RUNNING){ app_colors(); return 1; }
    fprintf(stderr, "app: closed (%d)\n", r);
    g_app_pending = 0;
    if(g_store_open && !capp_store_open()){ g_store_open = 0; storelink_close(); }
    apps_reload();                 /* its tile shows whether it is still running */
    fbpan_lend(0);
    lv_display_t *d = lv_display_get_default();
    lv_display_enable_invalidation(d, 1);
    lv_obj_invalidate(lv_display_get_screen_active(d));
    lv_obj_invalidate(lv_display_get_layer_bottom(d));
    lv_obj_invalidate(lv_display_get_layer_top(d));
    lv_obj_invalidate(lv_display_get_layer_sys(d));
    touch_return_from_app();
    frame_clock_refresh(true);
    if(!g_screen_off) ui_backlight(ui_effective_brightness());   /* the app may have left its own level */
    if(storelink_add()) addapp_open();
    else if(storelink_home()) screen_home();
    if(r == CAPP_NOT_STARTED) ui_toast("Launch failed");
    else if(r == CAPP_STUCK) ui_toast("App force-closed");
    return 0;
}

/* An app asks for the screen (a timer that has run out). LIT: the open app, so the panel only has to be lit. SHOW: one in the
 * background, whose turn it is. PRESS: the player has put the panel to sleep, and only the player wakes it, with a press of
 * the power key; its answer comes as a screen frame, and then we are asked again. */
enum { APP_ALERT_NONE, APP_ALERT_PRESS, APP_ALERT_LIT, APP_ALERT_SHOW };
static int app_alert(int panel_asleep, int can_press){
    static uint32_t pressed; static int waits;
    int light = capp_wants_light(0);
    if(!light){
        if(!capp_bg_wants() || g_app_pending == 1 || ui_theme_reload_pending()){ waits = 0; return APP_ALERT_NONE; }
        if(capp_active()){                   /* it goes behind the other one, or that one ends first */
            if(capp_make_room(lv_tick_get()) == 2) storelink_hide(1);
            return APP_ALERT_NONE;
        }
    }
    if(panel_asleep){
        if(!can_press || waits >= 5 || (waits && lv_tick_elaps(pressed) < 3000)) return APP_ALERT_NONE;   /* it stays dark: shown when somebody wakes it */
        waits++; pressed = lv_tick_get();
        return APP_ALERT_PRESS;
    }
    waits = 0;
    if(!light) return APP_ALERT_SHOW;
    (void)capp_wants_light(1);
    return APP_ALERT_LIT;
}

/* one-shot: re-request the player's current-track metadata shortly after launch,
 * in case the player wasn't ready when we sent the first 0202 at startup. */
static void state_sync_retry_cb(lv_timer_t *t){
    (void)t;
    ipc_send_probe("02020008");   /* silent: a miss during the connect race must not toast */
}

/* Bounded recovery; only a new identity or active transport cancellation restores eligibility. */
static void advance_probe_tick(int visible){
    static uint64_t token;
    static unsigned transport;
    static unsigned pos_seq;
    static uint32_t started, sent, pos_at;
    static long position;
    static int active, used, have_pos, was_visible = 1;
    uint32_t now = lv_tick_get();
    unsigned tx = ipc_transport_seq();
    track_state_t s; ipc_get_state(&s);
    int wake = visible && !was_visible;
    was_visible = visible;
    int changed = s.playback_token != token;
    if(changed){
        token = s.playback_token; active = used = have_pos = 0; pos_seq = 0;
    }
    if(!changed && tx != transport){
        if(active){ active = used = 0; }
        have_pos = 0; pos_seq = s.pos_seq; /* require progress after the action */
    }
    if(g_play_pending || book_session_active()){
        active = 0; used = 1;
    }
    transport = tx;
    int forward = 0;
    if(s.pos_seq != pos_seq && (int32_t)(s.pos_seq - s.path_seq) > 0){
        forward = have_pos && (uint32_t)(now - pos_at) <= 3000 && s.position_ms > position;
        if(have_pos && s.position_ms < position) active = 0;
        position = s.position_ms; pos_at = now; pos_seq = s.pos_seq; have_pos = 1;
    }
    if(active && (uint32_t)(now - started) >= 60000) active = 0;
    if(!visible) return;
    if(wake){ ipc_send_probe("02020008"); sent = now; }
    if(!s.have_track || !s.player_confirmed || s.provisional){ active = 0; return; }
    if(!used && forward && s.duration_ms > 1000 && s.position_ms >= s.duration_ms - 1000){
        used = active = 1; started = now;
        if(!wake){ ipc_send_probe("02020008"); sent = now; }
    }
    if(active && (uint32_t)(now - sent) >= 2000){
        ipc_send_probe("02020008"); sent = now;
    }
}

static int run_bounded(char *const argv[], int timeout_ms);   /* fork+exec with a hard timeout (defined below) */

/* Background ipc connect: at cold boot the player creates its /ui queue well
 * after we start (slower than launched-standalone), so a one-shot retry isn't
 * enough. Keep trying until /ui exists, then sync state and stop. */
static void ipc_connect_retry_cb(lv_timer_t *t){
    if(ipc_start()==0){
        fprintf(stderr,"ipc connected (deferred)\n"); fflush(stderr);
        /* NB: we no longer force SYSCONFIG.WORK_MODE here. A player restart bumps the IPC
         * generation, so localplayer_workmode_cb re-asserts Local per generation (0642=no-export +
         * 0666 route + 0657 LOCALPLAYER audio) once the new player settles. Forcing WORK_MODE
         * on every reconnect would clobber a deliberate per-session USB-Storage/USB-DAC pick;
         * the persisted default is set once at boot + by the flashed pre-launch gate. */
        ipc_send_probe("02020008");   /* request live track once connected (silent) */
        /* audio re-apply is handled by the main-loop seq gate (covers this deferred connect
         * AND a later player restart via seq-reset detection) - no premature send here. */
        lv_timer_del(t);
    }
}

/* Periodic IPC health check: re-establish the /ui receive queue if it was ever
 * lost. Does NOT poll the player (a periodic 02020008 would bump seq every tick
 * and needlessly re-push the Now-Playing/backdrop surfaces). A player restart is
 * self-healed on the next real send instead (ipc_send_internal reopens /player). */
static void ipc_health_cb(lv_timer_t *t){
    (void)t;
    if(!ipc_is_ready()) ipc_start();   /* cold-start retry if the rx thread never came up (idempotent) */
    else ipc_health_check();           /* detect + request recovery from a player queue restart */
}

/* Advances a still-image apply (a810 wait, deadline, finish, image cache drop); idle cost is one lock. */


/* async-signal-safe: log the fatal signal number to the boot log so a hard crash
 * is visible after the watchdog respawns. Runs on a dedicated alt stack. */
static void crash_log(int sig, siginfo_t *si, void *ucv){
    theme_selection_crashed();
    const char *m = "=== diskos CAUGHT FATAL SIGNAL ";
    int fd = open("/usr/data/diskos_boot.log", O_WRONLY|O_APPEND);
    if(fd>=0){ (void)si; (void)ucv;
        char b[8]; int n=sig, i=0; b[i++]=' ';
        if(n>=10){ b[i++]='0'+(n/10); } b[i++]='0'+(n%10); b[i++]='\n';
        write(fd,m,30); write(fd,b,i); close(fd); }
    signal(sig, SIG_DFL); raise(sig);
}

static void healthy_stop(int sig){
    theme_selection_healthy();
    signal(sig, SIG_DFL);
    raise(sig);
}

/* Boot-hang protection ------------------------------------------------------
 * Two independent guards keep the device from ever sitting in a black-screen
 * hang at boot (fiio_init's watchdog only respawns a DEAD mq_ui via `pgrep -x`,
 * never one that's alive-but-stuck in init - so an init hang is invisible to it):
 *
 *  1) run_bounded(): the blocking boot `system()` calls (sqlite WORK_MODE fix,
 *     hwclock -s) run as a killable child in its own process group with a hard
 *     timeout, so a locked DB or a busy RTC/I2C can't wedge init forever.
 *  2) an alarm(BOOT_DEADLINE_S) armed before risky init and disarmed once the
 *     first frame paints: if we never reach the main loop, SIGALRM _exit()s us
 *     (only our own process - never mq_player) so fiio_init respawns a fresh
 *     mq_ui instead of leaving a permanent black screen. */
/* PGID of the in-flight run_bounded child (0 = none), so the boot watchdog can
 * KILL it before exiting instead of abandoning a stuck child. A child stuck
 * before exec is still named "mq_ui" and would satisfy fiio_init's `pgrep -x mq_ui`
 * -> suppress our respawn; killing its group closes that hole. */
static volatile sig_atomic_t g_bounded_pgid = 0;
/* ...and its PID. The group only exists if setpgid worked; the PID always identifies the child, so every
 * kill path signals both. Registered and cleared with SIGALRM blocked (see run_bounded). */
static volatile sig_atomic_t g_bounded_pid = 0;

static void boot_alarm_handler(int sig){
    (void)sig;
    if(g_bounded_pgid > 0) kill(-(pid_t)g_bounded_pgid, SIGKILL);  /* never abandon a stuck child */
    if(g_bounded_pid > 0) kill((pid_t)g_bounded_pid, SIGKILL);     /* ...even if it never got its group */
    /* The diagnostic must never be able to PREVENT the exit. stderr points at the boot log on NAND, and
     * a write to the same storage that wedged us can block indefinitely - so re-arm first with the
     * DEFAULT disposition: if the write does block, SIGALRM then terminates us anyway and the firmware
     * watchdog still gets its respawn. All async-signal-safe. */
    signal(SIGALRM, SIG_DFL);
    { sigset_t s; sigemptyset(&s); sigaddset(&s, SIGALRM); sigprocmask(SIG_UNBLOCK, &s, NULL); }
    alarm(5);
    static const char m[] = "=== diskos BOOT WATCHDOG timeout -> exit for respawn ===\n";
    (void)write(2, m, sizeof m - 1);
    _exit(124);   /* async-signal-safe; fiio_init's `pgrep -x mq_ui` misses -> respawn */
}

/* Deferred reaper: a child SIGKILLed on timeout may sit in uninterruptible I/O past our ~1s bounded reap;
 * when it finally exits it becomes a zombie (we're still its parent). Without collection, repeated timeouts
 * (e.g. RTC saves on a flaky bus) accumulate zombies and can exhaust the process table. Retain the PID and
 * sweep it with a non-blocking waitpid on later run_bounded calls until it's collected. */
#define DEFER_REAP_MAX 16
static pid_t g_defer_reap[DEFER_REAP_MAX];
static void defer_reap_sweep(void){
    for(int i = 0; i < DEFER_REAP_MAX; i++){
        if(g_defer_reap[i] > 0){
            pid_t w = waitpid(g_defer_reap[i], NULL, WNOHANG);
            if(w == g_defer_reap[i] || (w < 0 && errno == ECHILD)) g_defer_reap[i] = 0;  /* collected or already gone */
        }
    }
}
static int defer_reap_has_slot(void){
    for(int i = 0; i < DEFER_REAP_MAX; i++) if(g_defer_reap[i] == 0) return 1;
    return 0;
}
static void defer_reap_add(pid_t p){
    for(int i = 0; i < DEFER_REAP_MAX; i++) if(g_defer_reap[i] == 0){ g_defer_reap[i] = p; return; }
    /* unreachable: run_bounded refuses to fork unless a slot is free, so a slot always exists here */
}

/* Run argv[] as a child in its own process group; wait up to timeout_ms.
 * On timeout, SIGKILL the group and reap with a bound. Returns 0 on clean exit,
 * -1 otherwise. Registers the child in g_bounded_pgid so the boot watchdog can
 * kill it on timeout rather than leaving an "mq_ui"-named process alive. */
static int run_bounded(char *const argv[], int timeout_ms){
    defer_reap_sweep();   /* opportunistically collect any previously-abandoned timed-out child */
    if(!defer_reap_has_slot()) return -1;   /* no reaping capacity (16 children stuck) -> refuse to fork rather
                                             * than spawn a child we couldn't track/reap -> bounds the leak at 16 */
    /* Block the deadline signal across fork + grouping + registration. A SIGALRM landing inside that
     * window used to exec the stock player while this child was not yet in g_bounded_pgid, leaving it
     * running - and, in the launcher, still able to mutate the settings database after stock started. */
    sigset_t alrm, prev;
    sigemptyset(&alrm); sigaddset(&alrm, SIGALRM);
    sigprocmask(SIG_BLOCK, &alrm, &prev);
    pid_t pid = fork();
    if(pid < 0){ sigprocmask(SIG_SETMASK, &prev, NULL); return -1; }
    if(pid == 0){
        setpgid(0, 0);                 /* own group: one kill takes any grandchildren too */
        sigprocmask(SIG_SETMASK, &prev, NULL);   /* the child must not inherit our blocked mask */
        for(int fd = 3; fd < 256; fd++) close(fd);   /* don't inherit our fb/mqueue/etc fds */
        int nul = open("/dev/null", O_RDWR);
        if(nul >= 0){ dup2(nul, 0); if(nul > 2) close(nul); }  /* no stdin; keep 1/2 = boot log */
        execvp(argv[0], argv);
        _exit(127);                    /* exec failed */
    }
    /* EACCES means the child already exec'd, which says nothing about whether ITS setpgid worked - so the
     * group is only claimed when it is verified to exist. */
    int grouped = (setpgid(pid, pid) == 0 || (errno == EACCES && getpgid(pid) == pid));
    g_bounded_pid = pid;                  /* always: the direct child is killable even without a group */
    g_bounded_pgid = grouped ? pid : 0;   /* only claim group-kill when the group really exists */
    sigprocmask(SIG_SETMASK, &prev, NULL);
    struct timespec t0; clock_gettime(CLOCK_MONOTONIC, &t0);
    int rc = -1;
    for(;;){
        int status = 0;
        /* Reap and unregister with the deadline BLOCKED: once waitpid collects the child its PID is free
         * for reuse, so a deadline firing between the reap and the unregister would signal a stranger. */
        sigprocmask(SIG_BLOCK, &alrm, NULL);
        pid_t w = waitpid(pid, &status, WNOHANG);
        if(w == pid){
            g_bounded_pid = 0; g_bounded_pgid = 0;
            sigprocmask(SIG_SETMASK, &prev, NULL);
            rc = (WIFEXITED(status) && WEXITSTATUS(status)==0) ? 0 : -1; break;
        }
        sigprocmask(SIG_SETMASK, &prev, NULL);
        if(w < 0 && errno != EINTR && errno != ECHILD){ rc = -1; break; }
        struct timespec now; clock_gettime(CLOCK_MONOTONIC, &now);
        long ms = (now.tv_sec - t0.tv_sec)*1000 + (now.tv_nsec - t0.tv_nsec)/1000000;
        if(ms >= timeout_ms){
            if(grouped) kill(-pid, SIGKILL);   /* the group, when we know one was established */
            kill(pid, SIGKILL);                /* and the child itself, always */
            /* bounded reap: try up to ~1s, then hand the PID to the deferred reaper (a D-state child that
             * outlives this window would otherwise zombie on its eventual exit) - never block indefinitely. */
            int reaped = 0;
            sigprocmask(SIG_BLOCK, &alrm, NULL);        /* same reap/unregister rule as above */
            for(int k = 0; k < 100; k++){ if(waitpid(pid, &status, WNOHANG) == pid){ reaped = 1; break; } usleep(10000); }
            if(!reaped) defer_reap_add(pid);
            g_bounded_pid = 0; g_bounded_pgid = 0;
            sigprocmask(SIG_SETMASK, &prev, NULL);
            rc = -1; break;
        }
        usleep(10000);                 /* 10ms poll granularity */
    }
    sigprocmask(SIG_BLOCK, &alrm, NULL);
    g_bounded_pid = 0; g_bounded_pgid = 0;
    sigprocmask(SIG_SETMASK, &prev, NULL);
    return rc;
}

/* the frequent polls (album-art 120ms, lyrics 500ms, weather 1s); paused while the
 * screen is fully off so the main loop can deep-idle instead of waking ~8x/s. */
static lv_timer_t *g_t_art, *g_t_lyr, *g_t_wx, *g_t_status, *g_t_clock, *g_t_storage, *g_t_book;
static void polls_set_paused(int paused){
    if(!g_t_art) return;
    /* IMPORTANT: g_t_status (battery/wifi/BT, 3s) is DELIBERATELY left running at screen-off. Its
     * periodic fuel-gauge I2C read + timer wake is a keep-alive that prevents a device-level idle
     * FREEZE: with NOTHING polling at full screen-off, the stock player's idle DAC power-down leaves
     * the CS43131 (I2C bus 3) half-powered and a later transaction NOACKs, wedging the Ingenic I2C
     * controller and the whole SoC (device-verified 2026-08-26: stock never sleeps the screen and
     * never freezes; pausing this poll at screen-off is what introduced the freeze). Only the visual
     * polls (art/lyrics/weather) pause - they wake nothing useful behind a dark screen. */
    if(paused){ lv_timer_pause(g_t_art); lv_timer_pause(g_t_clock); lv_timer_pause(g_t_lyr); lv_timer_pause(g_t_wx); }
    else {
        if(lv_timer_get_paused(g_t_wx)) weather_wake();
        lv_timer_resume(g_t_clock); lv_timer_resume(g_t_lyr); lv_timer_resume(g_t_wx);
    }
}

/* Periodic RTC save WITHOUT blocking the UI thread. It used to run `hwclock -w` through run_bounded, which
 * waits on the UI thread: normally a few ms, but with a busy RTC/I2C bus up to its 3 s deadline plus ~1 s of
 * reaping, every 5 minutes. Now the tick only STARTS the child (own process group, same child setup as
 * run_bounded) and a short poll timer, alive only while a save is in flight, collects it; the first poll after the
 * deadline kills the group and hands the PID to the deferred reaper. The poll runs on the UI loop, so while that loop
 * is busy elsewhere (e.g. an app owns the screen) a stuck save lives until the loop resumes - it only ever costs a
 * process, never UI time. At most one save is in flight. */
#define RTC_SAVE_TIMEOUT_MS 3000
static pid_t g_rtc_pid;              /* in-flight `hwclock -w` child, 0 = none */
static int g_rtc_grouped;            /* its process group was verified to exist */
static uint32_t g_rtc_t0;            /* lv_tick when it started */
static int g_rtc_save_pending;       /* manual save requested while a child was in flight */
static void hwclock_save_tick(lv_timer_t *t);
static void rtc_save_poll(lv_timer_t *t){
    int status = 0;
    pid_t w = waitpid(g_rtc_pid, &status, WNOHANG);
    if(w == g_rtc_pid || (w < 0 && errno == ECHILD)) goto done;
    if(lv_tick_elaps(g_rtc_t0) < RTC_SAVE_TIMEOUT_MS) return;                                     /* still running */
    if(g_rtc_grouped) kill(-g_rtc_pid, SIGKILL);
    kill(g_rtc_pid, SIGKILL);
    if(waitpid(g_rtc_pid, &status, WNOHANG) != g_rtc_pid) defer_reap_add(g_rtc_pid);   /* collected later */
    fprintf(stderr, "rtc save: timed out after %d ms, killed\n", RTC_SAVE_TIMEOUT_MS);
done:
    g_rtc_pid = 0; lv_timer_del(t);
    if(g_rtc_save_pending){
        g_rtc_save_pending = 0;
        hwclock_save_tick(NULL);
    }
}
static void hwclock_save_tick(lv_timer_t *t){
    (void)t;
    if(g_rtc_pid) return;                    /* the previous save is still in flight: its poll times it out */
    defer_reap_sweep();
    if(!defer_reap_has_slot()) return;       /* same leak bound as run_bounded: never a child we couldn't reap */
    pid_t pid = fork();
    if(pid < 0) return;
    if(pid == 0){
        setpgid(0, 0);
        for(int fd = 3; fd < 256; fd++) close(fd);
        int nul = open("/dev/null", O_RDWR);
        if(nul >= 0){ dup2(nul, 0); if(nul > 2) close(nul); }
        char *a[] = { "hwclock", "-w", NULL };
        execvp(a[0], a);
        _exit(127);
    }
    g_rtc_grouped = (setpgid(pid, pid) == 0 || (errno == EACCES && getpgid(pid) == pid));
    g_rtc_pid = pid;
    g_rtc_t0 = lv_tick_get();
    if(!lv_timer_create(rtc_save_poll, 100, NULL)){     /* no poll timer: fall back to a bounded kill now */
        if(g_rtc_grouped) kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        if(waitpid(pid, NULL, WNOHANG) != pid) defer_reap_add(pid);
        g_rtc_pid = 0;
    }
}

void ui_rtc_save_now(void){           /* Date & Time: persist a hand-set clock right away */
    if(g_rtc_pid){ g_rtc_save_pending = 1; return; }
    hwclock_save_tick(NULL);
}
static int rtc_save_children_pending(void){
    if(g_rtc_pid > 0) return 1;
    /* A timed-out RTC child is tracked in the shared deferred reaper. */
    defer_reap_sweep();
    for(int i = 0; i < DEFER_REAP_MAX; i++)
        if(g_defer_reap[i] > 0) return 1;
    return 0;
}

/* Bounded external command, exposed so saver.c can decode the vinyl cover without an unbounded popen. */
int ui_run_bounded(char *const argv[], int timeout_ms){ return run_bounded(argv, timeout_ms); }

/* ---- rim (circumference) scroll -------------------------------------------
 * Drag a finger around the screen EDGE to fly through long lists, like a crown.
 * State machine IDLE->CANDIDATE->OWNED:
 *  - press inside the rim band arms a CANDIDATE but does NOT consume (taps/normal
 *    centre scroll keep working; LVGL still owns the touch).
 *  - on move, commit to OWNED only when travel is mostly TANGENTIAL (around the
 *    rim) and exceeds a threshold -> this is what distinguishes a rim drag from
 *    the radial back-swipe / pull-down. On commit, lv_indev_wait_release() makes
 *    LVGL drop its own list-scroll so we don't double-scroll; we drive
 *    lv_obj_scroll_by() ourselves from the angular delta.
 *  - release consumes the gesture (skips nav) only if it actually committed. */
#define RIM_R_MIN       146
#define RIM_R_MAX       182
#define RIM_REL_R_MIN   122      /* hysteresis: keep owning until finger drifts well inside */
#define RIM_COMMIT_TANG 22.0f    /* tangential travel (px) to commit */
#define RIM_PX_PER_RAD  180.0f   /* ~quarter-turn = one screen on the ~268px list */
#define RIM_ALB_PER_RAD 1.5f     /* cover flow: albums advanced per radian of rim travel */
enum { RIM_IDLE, RIM_CAND, RIM_OWN };
static int rim_state, rim_sx, rim_sy;
static bool rim_cover, rim_angle_valid;
static double rim_angle, rim_unwrapped, rim_travel;
static motion_track_t rim_history;
static lv_obj_t *rim_scroller;

static lv_obj_t *ui_active_scroller(void){
    switch(screen_current()){
        case SCR_LIBRARY: return library_scroller();
        case SCR_PLVIEW:  return playlistview_scroller();
        case SCR_SEARCH:  return search_scroller();
        case SCR_APPS:    return apps_scroller();
        default:          return NULL;
    }
}
/* Frame trace only: the scrolled content (the list LVGL is scrolling, else the screen's own list). */
static int32_t trace_content_position(lv_obj_t **obj){
    if(screen_backdrag_owned() || screen_backdrag_settling()){
        *obj = screen_backdrag_root();
        return screen_backdrag_position();
    }
    if(screen_current() == SCR_ALBUMWALL){
        *obj = screen_get_root(SCR_ALBUMWALL);
        return albumwall_motion_position();
    }
    lv_obj_t *o = g_touch ? lv_indev_get_scroll_obj(g_touch) : NULL;
    if(!o) o = touch_scroll_target();
    if(!o) o = ui_active_scroller();
    return ftrace_scroll_position(o, obj);
}
static double rim_ang(int x, int y){ return atan2(y - 180, x - 180); }

static void rim_cancel(void)
{
    rim_state = RIM_IDLE;
    rim_scroller = NULL;
    rim_cover = false;
}

static void rim_press(int x, int y, int64_t time)
{
    rim_cancel();
    double radius = hypot(x - 180, y - 180);
    if(radius < RIM_R_MIN || radius > RIM_R_MAX) return;
    rim_cover = screen_current() == SCR_ALBUMWALL;
    rim_scroller = ui_active_scroller();
    if(!rim_cover && !rim_scroller) return;
    rim_sx = x;
    rim_sy = y;
    rim_angle = rim_ang(x, y);
    rim_angle_valid = true;
    if(!rim_cover) touch_scroll_arm_list(rim_scroller);
    rim_unwrapped = rim_travel = 0;
    motion_track_reset(&rim_history);
    motion_track_add(&rim_history, time, 0, 0);
    rim_state = RIM_CAND;
}

static bool rim_move(lv_indev_t *in, lv_point_t point, disc_touch_sample_t sample)
{
    if(rim_state == RIM_IDLE) return false;
    double rx = point.x - 180, ry = point.y - 180;
    double r = hypot(rx, ry);
    if(r < RIM_REL_R_MIN){
        if(rim_state == RIM_CAND){
            rim_cancel();
            return false;
        }
        rim_angle_valid = false;
        motion_track_reset(&rim_history);
        return true;
    }

    double angle = rim_ang(point.x, point.y);
    double step = rim_angle_valid ? remainder(angle - rim_angle, 2 * M_PI) : 0;
    rim_angle = angle;
    rim_angle_valid = true;
    if(rim_state == RIM_OWN && fabs(step) > 1.2){
        motion_track_reset(&rim_history);
        motion_track_add(&rim_history, sample.time_us,
                         rim_unwrapped * RIM_PX_PER_RAD, 0);
        return true;
    }
    rim_unwrapped += step;
    motion_track_add(&rim_history, sample.time_us, rim_unwrapped * RIM_PX_PER_RAD, 0);
    if(rim_state == RIM_CAND){
        double dx = point.x - rim_sx, dy = point.y - rim_sy;
        double tangent = fabs((-ry * dx + rx * dy) / r);
        double radial = fabs((rx * dx + ry * dy) / r);
        if(tangent < RIM_COMMIT_TANG || tangent <= radial) return false;
        if(rim_cover){
            lv_indev_wait_release(in);
            albumwall_drag_begin();
        } else if(rim_scroller != ui_active_scroller() || !touch_scroll_list_armed(rim_scroller) ||
                  !touch_scroll_begin(rim_scroller, in)){
            rim_cancel();
            return false;
        }
        rim_state = RIM_OWN;
        return true;
    }

    double speed, unused;
    motion_track_velocity(&rim_history, &speed, &unused);
    if(rim_cover){
        rim_travel += step * RIM_ALB_PER_RAD;
        albumwall_drag_offset(rim_travel);
    } else {
        double gain = LV_MIN(6.0, 1.0 + fabs(speed) / RIM_PX_PER_RAD / 4.0);
        rim_travel -= step * RIM_PX_PER_RAD * gain;
        touch_scroll_drag(rim_travel, sample.sequence);
    }
    return true;
}

static void rim_release(disc_touch_sample_t sample)
{
    if(rim_state == RIM_OWN){
        if(rim_cover){
            double speed, unused;
            motion_track_velocity(&rim_history, &speed, &unused);
            albumwall_drag_end(sample.time_us, speed / RIM_PX_PER_RAD * RIM_ALB_PER_RAD);
        } else touch_scroll_lift(sample.time_us, 0, !screen_anim_on(), sample.sequence);
    }
    rim_cancel();
}

/* ---- swipe up from the bottom edge for Home; a left-edge Back at any speed (owner 2026-10-22) ----
 * Where either may apply: not on Home (nothing to go back to), Quick Settings or the screensaver (their own swipe
 * rules), and not while the keyboard, a dialog/menu on the top layer, full-screen art, the sleep popover or a launched
 * app owns the touch, or the panel is off. Those keep today's rules exactly. `latched` = the press began on an
 * overlay LVGL owns. */
static int nav_swipe_ok(int scr, int latched, int lit){
    return !latched && lit && scr != SCR_HOME && scr != SCR_QUICK && scr != SCR_SAVER &&
           !kbinput_active() && !ui_np_fsart_active() && !ui_np_overlay_active() && !g_app_pending &&
           !apps_moving() && !screen_modal_open();
}
/* Home in one step (every screen above it closes, nothing in between is drawn; Library reopens at its top level).
 * A cover-flow drag that the press armed is cancelled first, as a Back does. */
static void go_home(int cur){
    if(cur == SCR_ALBUMWALL) albumwall_drag_cancel();
    fprintf(stderr,"HOME swipe from screen %d\n", cur); fflush(stderr);
    screen_home();
}
/* The interactive Back rechecks this when it commits after the lift (the finger is up, so nothing is latched). */
static int backdrag_gate(void)
{
    return !shutdown_input_blocked() &&
           nav_swipe_ok(screen_current(), 0, ui_screen_backlight_on());
}
enum { BACK_TOUCH_NONE, BACK_TOUCH_DRAG, BACK_TOUCH_RIM, BACK_TOUCH_SUPPRESSED,
       BACK_TOUCH_LIST, BACK_TOUCH_COVER };

static struct {
    lv_point_t real, held, origin;
    lv_obj_t *list;
    motion_track_t history;
    disc_touch_sample_t sample;
    uint32_t report_ms, visual_sequence;
    int screen, owner;
    bool down, edge, sheet, apps, eligible, native_scroll, cancelled, undecided, control, seek_owned;
    bool home_start, legacy_press_paired, grid_touch, coast_paused;
    lv_point_t home_origin;
    int claim_y;
    bool blocked, consumed, contact_report, changed, retired;
} back_touch;

static bool discarding_touch;

static void back_touch_begin_frame(int blocked)
{
    if(g_screen_off) ui_volume_cancel_touch(g_touch);
    back_touch.blocked = blocked;
    back_touch.retired = false;
}

static struct {
    lv_indev_state_t prev_ts;
    uint32_t last_activity, sms;
    int sx, sy, lastx, lasty, s_press_scr;
    int shutdown_input, shutdown_touch, woke, bl_state, player_off;
    int nav_press_ok, edge_back, cover_tap, fsart_touch, sleep_touch, modal_touch;
} touch_loop;

static lv_point_t back_touch_point(lv_indev_t *in, lv_point_t p)
{
    switch(lv_display_get_rotation(lv_indev_get_display(in))){
    case LV_DISPLAY_ROTATION_90:  return (lv_point_t){359 - p.y, p.x};
    case LV_DISPLAY_ROTATION_180: return (lv_point_t){359 - p.x, 359 - p.y};
    case LV_DISPLAY_ROTATION_270: return (lv_point_t){p.y, 359 - p.x};
    default:                      return p;
    }
}

static bool home_start_ok(lv_indev_t *in, lv_point_t p)
{
    if((unsigned)p.x >= 360 || p.y < HOME_SWIPE_Y || p.y >= 360) return false;

    /* The first contact must be clear of the viewport, even at a scroll boundary. */
    lv_obj_t *root = lv_display_get_screen_active(lv_indev_get_display(in));
    if(!root) return false;
    for(lv_obj_t *o = lv_indev_search_obj(root, &p); o; o = lv_obj_get_parent(o)){
        if(!lv_obj_has_flag(o, LV_OBJ_FLAG_SCROLLABLE)) continue;
        lv_dir_t dir = lv_obj_get_scroll_dir(o);
        if(!(dir & LV_DIR_VER)) continue;
        if(dir == LV_DIR_VER || lv_obj_get_scroll_top(o) > 0 ||
           lv_obj_get_scroll_bottom(o) > 0) return false;
    }
    return true;
}

static bool home_swipe_from_origin(int x, int y)
{
    if(!back_touch.home_start || !back_touch.legacy_press_paired) return false;
    int dx = x - back_touch.home_origin.x;
    int up = back_touch.home_origin.y - y;
    return up >= g_swipe_thresh && up > 2 * abs(dx);
}

static bool touch_view_live(void)
{
    return !shutdown_input_blocked() && ui_screen_backlight_on() &&
           screen_current() == back_touch.screen && !kbinput_active() &&
           (!back_touch.contact_report || back_touch.screen != SCR_LIBRARY ||
            library_grid_open() == back_touch.grid_touch) &&
           !screen_dialog_open() && !ui_np_fsart_active() &&
           !ui_np_overlay_active() && !g_app_pending;
}

static int qsdrag_gate(void)
{
    return !back_touch.blocked && touch_view_live() && !screen_modal_open();
}

static void touch_motion_cancel(void)
{
    touch_scroll_cancel();
    albumwall_drag_cancel();
    screen_backdrag_abort();
    rim_cancel();
    ui_np_seek_cancel();
    back_touch.visual_sequence = 0;
}

static void back_touch_arbitrate(lv_indev_t *in, lv_point_t p, bool down)
{
    disc_touch_sample_t sample = back_touch.sample;
    int dx = p.x - back_touch.origin.x, dy = p.y - back_touch.origin.y;
    bool live = !back_touch.blocked && touch_view_live();
    uint32_t now = back_touch.report_ms;

    switch(back_touch.owner){
    case BACK_TOUCH_SUPPRESSED:
        return;
    case BACK_TOUCH_DRAG:
        if(!live || screen_modal_open()) screen_backdrag_abort();
        else if(down) screen_backdrag_move(p.x, p.y, now, 1);
        return;
    case BACK_TOUCH_RIM:
        if(live) rim_move(in, p, sample);
        else { touch_motion_cancel(); back_touch.owner = BACK_TOUCH_SUPPRESSED; }
        return;
    case BACK_TOUCH_LIST:
        if(live && touch_scroll_target()) touch_scroll_drag(p.y - back_touch.claim_y, sample.sequence);
        else { touch_motion_cancel(); back_touch.owner = BACK_TOUCH_SUPPRESSED; }
        return;
    case BACK_TOUCH_COVER:
        if(live) albumwall_drag_offset(-dx / ALBUMWALL_DRAG_PX_PER_ALBUM);
        else { touch_motion_cancel(); back_touch.owner = BACK_TOUCH_SUPPRESSED; }
        return;
    default:
        break;
    }

    if(lv_indev_get_scroll_obj(in)) back_touch.native_scroll = true;
    if(!live || !back_touch.eligible || back_touch.native_scroll || back_touch.control){
        if(back_touch.owner == BACK_TOUCH_NONE && back_touch.undecided && !live){
            back_touch.owner = BACK_TOUCH_SUPPRESSED;
            lv_indev_wait_release(in);
        }
        screen_backdrag_abort();
        rim_cancel();
        if(!live){
            back_touch.eligible = false;
            if(back_touch.edge || back_touch.sheet || back_touch.apps || back_touch.list || back_touch.undecided)
                back_touch.cancelled = true;
        }
        return;
    }
    if(rim_move(in, p, sample)){
        screen_backdrag_abort();
        back_touch.home_start = false;
        back_touch.coast_paused = false;
        back_touch.owner = BACK_TOUCH_RIM;
        return;
    }
    if((back_touch.edge && backdrag_gate()) ||
       ((back_touch.sheet || back_touch.apps) && !back_touch.seek_owned && qsdrag_gate())){
        int claimed = down ? screen_backdrag_move(p.x, p.y, now, 1) : screen_backdrag_claim(p.x, p.y);
        if(claimed){
            if(back_touch.coast_paused && screen_backdrag_root() == screen_get_root(SCR_QUICK))
                touch_scroll_cancel();
            back_touch.coast_paused = false;
            rim_cancel();
            if(back_touch.screen == SCR_ALBUMWALL) albumwall_drag_cancel();
            if(back_touch.screen == SCR_NOWPLAYING) ui_np_seek_cancel();
            touch_loop.edge_back = touch_loop.nav_press_ok = 0;
            lv_indev_wait_release(in);
            back_touch.owner = BACK_TOUCH_DRAG;
            return;
        }
    }

    if(back_touch.list && !touch_scroll_list_armed(back_touch.list)){
        lv_indev_wait_release(in);
        back_touch.owner = BACK_TOUCH_SUPPRESSED;
        back_touch.home_start = false;
        screen_backdrag_abort();
        rim_cancel();
        return;
    }
    if(back_touch.list){
        if(touch_scroll_can_claim(dx, dy)){
            screen_backdrag_abort();
            rim_cancel();
            back_touch.owner = BACK_TOUCH_LIST;
            back_touch.coast_paused = false;
            back_touch.claim_y = p.y;
            if(!touch_scroll_begin(back_touch.list, in)) back_touch.owner = BACK_TOUCH_SUPPRESSED;
            return;
        }
        if(touch_scroll_hold(dx, dy)){
            back_touch.undecided = true;
            lv_indev_wait_release(in);
        }
    }
    if(back_touch.screen == SCR_ALBUMWALL && rim_state == RIM_IDLE &&
       back_touch.origin.x >= BACK_START_MAX_X && abs(dx) >= TOUCH_SCROLL_LIMIT && abs(dx) > abs(dy)){
        lv_indev_wait_release(in);
        albumwall_drag_begin();
        albumwall_drag_offset(-dx / ALBUMWALL_DRAG_PX_PER_ALBUM);
        back_touch.owner = BACK_TOUCH_COVER;
    }
}

static void back_touch_filter(lv_indev_t *in, lv_indev_data_t *data, bool interrupted)
{
    bool valid = (unsigned)data->point.x < 360 && (unsigned)data->point.y < 360;
    lv_point_t previous = back_touch.real;
    if(valid && !interrupted) back_touch.real = back_touch_point(in, data->point);
    lv_point_t p = back_touch.real;
    back_touch.changed = previous.x != p.x || previous.y != p.y;
    bool down = data->state == LV_INDEV_STATE_PRESSED;
    bool was_down = back_touch.down;
    back_touch.down = down;
    back_touch.contact_report = down || was_down || interrupted;
    back_touch.sample = disc_touch_sample(in);
    if(discarding_touch || g_app_pending){
        lv_indev_wait_release(in);
        back_touch.owner = BACK_TOUCH_SUPPRESSED;
        back_touch.consumed = true;
        back_touch.home_start = false;
        back_touch.eligible = false;
        back_touch.list = NULL;
        data->point = back_touch.held;
        data->enc_diff = 0;
        return;
    }
    /* fb_pan supplies an LVGL tick from the same monotonic clock. */
    back_touch.report_ms = back_touch.sample.real ? (uint32_t)(back_touch.sample.time_us / 1000) : lv_tick_get();

    if(interrupted){
        back_touch.home_start = false;
        if(!screen_backdrag_settling()){
            touch_motion_cancel();
            if(back_touch.owner == BACK_TOUCH_DRAG)
                screen_backdrag_release(p.x, p.y, back_touch.report_ms, 0);
        }
        motion_track_reset(&back_touch.history);
        back_touch.retired = was_down && !down && disc_touch_release_cancelled(in);
        back_touch.owner = back_touch.retired ? BACK_TOUCH_NONE : BACK_TOUCH_SUPPRESSED;
        lv_indev_wait_release(in);
    } else if(down && !was_down){
        back_touch.retired = false;
        if(albumwall_motion_running()) albumwall_drag_cancel();
        touch_scroll_restore_chain();
        if(back_touch.blocked) lv_indev_wait_release(in);
        back_touch.screen = screen_current();
        back_touch.grid_touch = back_touch.screen == SCR_LIBRARY && library_grid_open();
        back_touch.origin = p;
        lv_point_t origin;
        back_touch.home_origin = disc_touch_press_origin(in, &origin) ? back_touch_point(in, origin) : p;
        if(back_touch.screen == SCR_HOME || back_touch.screen == SCR_LIBRARY || back_touch.screen == SCR_LYRICS)
            back_touch.origin = back_touch.home_origin;
        back_touch.legacy_press_paired = false;
        back_touch.edge = back_touch.sheet = back_touch.apps = back_touch.seek_owned = false;
        back_touch.native_scroll = back_touch.cancelled = back_touch.undecided = false;
        back_touch.control = screen_on_drag_control(p.x, p.y);
        back_touch.owner = BACK_TOUCH_NONE;
        bool eligible = valid && !back_touch.blocked && touch_view_live() &&
                        !ui_volume_hit(p.x, p.y) && back_touch.screen != SCR_SAVER;
        back_touch.coast_paused = false;
        if(touch_scroll_target() && !screen_backdrag_settling()){
            back_touch.coast_paused = eligible && !back_touch.control && back_touch.screen == SCR_LIBRARY &&
                back_touch.origin.x < BACK_START_MAX_X && backdrag_gate() &&
                touch_scroll_pause(library_scroller());
            if(!back_touch.coast_paused){
                touch_scroll_cancel();
                lv_obj_update_layout(lv_screen_active());
                back_touch.control = screen_on_drag_control(p.x, p.y);
            }
        }
        back_touch.eligible = eligible;
        back_touch.list = eligible && !back_touch.grid_touch ?
            touch_scroll_candidate(touch_scroll_hit(in, p), &back_touch.control) : NULL;
        back_touch.home_start = eligible && !back_touch.grid_touch && home_start_ok(in, back_touch.home_origin);
        motion_track_reset(&back_touch.history);
        motion_track_add(&back_touch.history, back_touch.sample.time_us, p.x, p.y);
        if(screen_backdrag_settling()){
            back_touch.owner = BACK_TOUCH_SUPPRESSED;
            lv_indev_wait_release(in);
        } else if(eligible && !back_touch.control){
            lv_point_t press = back_touch.origin;
            back_touch.edge = screen_backdrag_press(press.x, press.y, back_touch.report_ms,
                                                   press.x < BACK_START_MAX_X && backdrag_gate());
            back_touch.sheet = !back_touch.grid_touch &&
                screen_qsdrag_arm(press.x, press.y, back_touch.report_ms, qsdrag_gate);
            back_touch.apps = screen_appsdrag_arm(press.x, press.y, back_touch.report_ms, qsdrag_gate);
            if(!back_touch.grid_touch) rim_press(p.x, p.y, back_touch.sample.time_us);
        }
    } else if(was_down){
        if((!down && disc_touch_lift_timed_out(in, 700)) || lv_indev_get_scroll_obj(in))
            back_touch.home_start = false;
        motion_track_add(&back_touch.history, back_touch.sample.time_us, p.x, p.y);
        back_touch_arbitrate(in, p, down);
        if(!down && back_touch.coast_paused){
            touch_scroll_cancel();
            back_touch.coast_paused = false;
        }
    }

    if(!interrupted && back_touch.changed &&
       (back_touch.owner == BACK_TOUCH_DRAG || back_touch.owner == BACK_TOUCH_COVER ||
        (back_touch.owner == BACK_TOUCH_RIM && rim_cover)))
        back_touch.visual_sequence = back_touch.sample.sequence;

    back_touch.consumed = back_touch.retired || back_touch.owner != BACK_TOUCH_NONE;
    if(back_touch.consumed || back_touch.undecided){
        data->point = back_touch.held;
        data->enc_diff = 0;
    } else back_touch.held = data->point;
}

static void touch_legacy_dispatch(void)
{
    if(g_touch){
        lv_indev_state_t ts = lv_indev_get_state(g_touch);
        lv_point_t p = back_touch.real;
        int consumed = back_touch.consumed || back_touch.owner != BACK_TOUCH_NONE;
        if(consumed) touch_loop.prev_ts = LV_INDEV_STATE_RELEASED;
        if(touch_loop.shutdown_touch){
            touch_loop.edge_back = 0; touch_loop.nav_press_ok = 0;
            screen_backdrag_abort();
            rim_cancel();
            albumwall_drag_cancel();
            ui_np_seek_cancel();
            touch_loop.cover_tap = touch_loop.fsart_touch = touch_loop.sleep_touch = touch_loop.woke = 0;
            touch_loop.modal_touch = 0;
            touch_loop.prev_ts = LV_INDEV_STATE_RELEASED;
            if(!touch_loop.shutdown_input && !back_touch.down) touch_loop.shutdown_touch = 0;
        } else if(touch_loop.woke){
            /* Includes raw-evdev wake, even if LVGL coalesced the press. */
            touch_loop.last_activity = lv_tick_get();
            if(ts == LV_INDEV_STATE_RELEASED) touch_loop.woke = 0;
        } else if(kbinput_active() && touch_loop.bl_state != 2){
            /* the modal keyboard owns all touch - don't run nav gestures */
            touch_loop.edge_back = 0; touch_loop.nav_press_ok = 0;
            screen_backdrag_abort();
        } else if(consumed){
            touch_loop.last_activity = lv_tick_get();
            touch_loop.edge_back = 0;
            touch_loop.nav_press_ok = 0;
        } else if(ts==LV_INDEV_STATE_PRESSED && touch_loop.prev_ts==LV_INDEV_STATE_RELEASED){
            /* press edge: start of a potential swipe */
            touch_loop.last_activity = lv_tick_get();
            if(touch_loop.bl_state == 2 || screen_current()==SCR_SAVER){
                /* a touch on an off screen or the saver only wakes, through its release (a dimmed screen stays usable) */
                if(touch_loop.bl_state && !touch_loop.player_off){ wake_backlight(ui_effective_brightness()); touch_loop.bl_state = 0; g_screen_off = 0; }
                if(screen_current()==SCR_SAVER) screen_back();
                touch_loop.woke = 1;
            } else {
                touch_loop.sx=p.x; touch_loop.sy=p.y; touch_loop.lastx=p.x; touch_loop.lasty=p.y; touch_loop.sms=back_touch.report_ms;
                g_press_sx = g_press_lx = p.x; g_press_sy = g_press_ly = p.y;
                touch_loop.s_press_scr=screen_current();   /* a gesture belongs to the screen it STARTED on */
                back_touch.legacy_press_paired = back_touch.screen == touch_loop.s_press_scr;
                touch_loop.cover_tap = 0;
                touch_loop.fsart_touch = ui_np_fsart_active();   /* latch: overlay owns this whole gesture */
                touch_loop.sleep_touch = ui_np_overlay_active(); /* latch: the sleep popover owns this whole gesture */
                /* latch: a dialog (or a press on the volume overlay) owns this whole gesture. g_touch_modal_press keeps
                 * a dialog LVGL saw at the press even if a timer removed it before this check */
                touch_loop.modal_touch = g_touch_modal_press ||
                              screen_dialog_open() || ui_volume_hit(touch_loop.sx, touch_loop.sy);
                if(!touch_loop.fsart_touch && !touch_loop.sleep_touch && !touch_loop.modal_touch &&
                   screen_current()==SCR_NOWPLAYING){
                    /* A press within the album-cover square (centre 180,116; ~148px) is a
                     * candidate to open full-screen art - DON'T arm a seek there, so the tap
                     * can't be eaten by the ring (LVGL's cover click opens it). Presses
                     * elsewhere on NP drive the seek. */
                    if(ui_np_cover_hit(touch_loop.sx, touch_loop.sy)) touch_loop.cover_tap = 1;   /* wherever the theme put the cover */
                    else ui_np_seek_press(touch_loop.sx, touch_loop.sy);   /* (it never arms in the bottom band: that is the Home swipe's) */
                }
                if(touch_loop.s_press_scr == SCR_HOME || touch_loop.s_press_scr == SCR_LIBRARY ||
                   touch_loop.s_press_scr == SCR_LYRICS){
                    touch_loop.sx = back_touch.origin.x;
                    touch_loop.sy = back_touch.origin.y;
                }
                touch_loop.nav_press_ok = nav_swipe_ok(touch_loop.s_press_scr, touch_loop.fsart_touch || touch_loop.sleep_touch || touch_loop.modal_touch, touch_loop.bl_state != 2);
                touch_loop.edge_back = touch_loop.nav_press_ok && touch_loop.sx < BACK_START_MAX_X && !screen_on_drag_control(touch_loop.sx, touch_loop.sy);   /* a slow slide from the left edge is still a Back; a slider keeps its drag */
                fprintf(stderr,"TAP x=%d y=%d\n",touch_loop.sx,touch_loop.sy); fflush(stderr);
                if(g_dbg && g_dbgdot){
                    lv_obj_set_pos(g_dbgdot, touch_loop.sx-13, touch_loop.sy-13);
                    lv_obj_clear_flag(g_dbgdot, LV_OBJ_FLAG_HIDDEN);
                }
            }
        } else if(ts==LV_INDEV_STATE_PRESSED){
            touch_loop.last_activity = lv_tick_get();
            touch_loop.lastx=p.x; touch_loop.lasty=p.y; g_press_lx=p.x; g_press_ly=p.y;
            if(!touch_loop.modal_touch && screen_dialog_open()){
                /* a dialog opened under a gesture that was already running: end whatever it armed (rim scroll, cover-flow
                 * drag, ring seek) so nothing keeps acting on the screen behind the dialog */
                touch_loop.modal_touch = 1;
                rim_cancel(); albumwall_drag_cancel(); ui_np_seek_cancel();
            }
            if(!touch_loop.modal_touch){
                if(screen_current()==SCR_NOWPLAYING && !ui_np_fsart_active() && !touch_loop.sleep_touch &&
                   ui_np_seek_move(p.x, p.y)) back_touch.seek_owned = true;
            }
            if(back_touch.cancelled || screen_current() != touch_loop.s_press_scr ||
               !nav_swipe_ok(screen_current(), touch_loop.fsart_touch || touch_loop.sleep_touch || touch_loop.modal_touch, touch_loop.bl_state != 2))
                touch_loop.nav_press_ok = 0;
            if(!touch_loop.nav_press_ok || back_touch.native_scroll ||
               (lv_indev_get_scroll_obj(g_touch) && lv_indev_get_scroll_dir(g_touch) == LV_DIR_VER))
                touch_loop.edge_back = 0;
        } else if(ts==LV_INDEV_STATE_RELEASED && touch_loop.prev_ts==LV_INDEV_STATE_PRESSED){
            /* The evdev driver can fuse the final movement into the release frame, so the last PRESSED
             * sample (lastx/lasty) may lag the true lift point. Fold the release coordinates in (bounds-
             * guarded against a garbage frame) BEFORE classifying, so a fast flick can't read as a small
             * tap and open/play an album (cover flow) or misfire a seek/swipe. */
            if(!touch_loop.modal_touch && screen_dialog_open()){
                /* a dialog first seen at the release (it opened after the last PRESSED sample): end what the
                 * gesture armed before anything below can commit it (a seek behind the dialog) */
                touch_loop.modal_touch = 1;
                rim_cancel();
                albumwall_drag_cancel();
                ui_np_seek_cancel();
            }
            if(p.x >= 0 && p.x < 360 && p.y >= 0 && p.y < 360){ touch_loop.lastx = p.x; touch_loop.lasty = p.y; g_press_lx = p.x; g_press_ly = p.y; }
            /* release edge: classify the swipe */
            int dx=touch_loop.lastx-touch_loop.sx, dy=touch_loop.lasty-touch_loop.sy;
            int adx=dx<0?-dx:dx, ady=dy<0?-dy:dy;
            uint32_t dt=back_touch.report_ms - touch_loop.sms;
            int cur=screen_current();
            /* fsart is owned entirely by LVGL (cover click opens, overlay click closes).
             * Swallow (never open/close/seek/nav) when the overlay is up / the press began
             * on it (fsart_touch), or when this is a genuine TAP that began on the cover
             * (cover_tap + small travel) - LVGL's cover click opens that one. A SWIPE that
             * merely started on the cover is NOT LVGL's (its cover click ignores slides), so
             * it must still fall through to nav (back/hub). Order-independent: only LVGL
             * mutates fsart state, so there's no open/close race. */
            int cover_tap_gesture = touch_loop.cover_tap && adx < 20 && ady < 20;
            int lvgl_owned = touch_loop.fsart_touch || cover_tap_gesture || touch_loop.sleep_touch || touch_loop.modal_touch;
            /* a committed seek on Now Playing consumes the gesture. Replay the (fused) final
             * position through the move handler first so the ring commits the release point, not
             * the last PRESSED sample. */
            int seek_consumed = 0;
            if(!lvgl_owned && cur==SCR_NOWPLAYING && !ui_np_fsart_active()){
                ui_np_seek_move(touch_loop.lastx, touch_loop.lasty);
                seek_consumed = ui_np_seek_release(touch_loop.lastx, touch_loop.lasty);
            }
            int vert = ady > adx*2, horiz = adx > ady*2;
            if(lvgl_owned || ui_np_fsart_active()){
                /* swallow - LVGL handled (or will handle) the open/close */
            } else if(!seek_consumed && !back_touch.cancelled && !screen_modal_open()){
            /* a left-edge Back may be slow (no time limit) when the press began where Back applies and nothing
             * else took the gesture; the final position still has to meet the rule, so sliding back before the
             * release is not a Back */
            int slow = touch_loop.edge_back && cur == touch_loop.s_press_scr && nav_swipe_ok(cur, 0, touch_loop.bl_state != 2);
            int back_swipe = horiz && dx >= g_swipe_thresh && (dt < 700 || slow) && touch_loop.sx < BACK_START_MAX_X;
            bool grid_open = cur == SCR_LIBRARY && library_grid_open();
            bool qs_release_ok = back_touch.legacy_press_paired && cur == touch_loop.s_press_scr &&
                                 !back_touch.control && !back_touch.native_scroll && !back_touch.seek_owned;
            if(qs_release_ok && !back_touch.grid_touch &&
               cur==SCR_QUICK && vert && dy<0 && ady>=g_swipe_thresh && dt<700){
                screen_back();                       /* swipe up closes quick settings */
            } else if(qs_release_ok && (!back_touch.grid_touch || grid_open) &&
                      cur!=SCR_QUICK && cur!=SCR_SAVER && touch_loop.sy<40 &&
                      vert && dy>0 && dy>=g_swipe_thresh && dt<700){
                screen_show(SCR_QUICK);              /* pull down from top edge */
                quicksettings_refresh(ui_view_playing());
            } else if(back_touch.grid_touch || grid_open){
                /* A grid press keeps its release even if the grid has closed. */
                if(back_touch.grid_touch && grid_open && touch_loop.s_press_scr == cur && back_swipe)
                    library_back();
            } else if(home_swipe_from_origin(touch_loop.lastx, touch_loop.lasty) && dt<700 &&
                      touch_loop.nav_press_ok && cur==touch_loop.s_press_scr && nav_swipe_ok(cur, 0, touch_loop.bl_state != 2)){
                go_home(cur);                        /* quick swipe up from the bottom edge = Home */
            } else if(back_touch.native_scroll){
                /* The native scroll keeps the release. */
            } else if(cur==SCR_NOWPLAYING){
                /* On Now Playing a nav swipe must be a LONG, STRAIGHT,
                 * horizontal slide (so it's not confused with a seek drag
                 * along the ring): right = hub, left = back. */
                if(adx >= NP_NAV_DIST && adx > ady*NP_NAV_STRAIGHT && (dt<900 || (slow && dx>0))){
                    if(dx < 0) screen_show(SCR_NPHUB);
                    else       screen_back();
                }
            } else if(cur==SCR_HOME && qs_release_ok && qsdrag_gate() && !back_touch.apps &&
                      horiz && dx<0 && adx>=g_swipe_thresh && dt<700){
                screen_apps_open();
            } else if(cur==SCR_ALBUMWALL && touch_loop.s_press_scr==SCR_ALBUMWALL){
                /* gated on s_press_scr so the very tap that OPENED the cover flow (a click on the
                 * Library "Albums" row) is never re-read here as a cover tap that plays. */
                if(touch_loop.sx < BACK_START_MAX_X && horiz && dx>0 && adx>=g_swipe_thresh && (dt<700 || slow)){
                    albumwall_drag_cancel();            /* left-edge right-swipe = back (drag wasn't armed here) */
                    screen_back();
                } else if(adx<18 && ady<18 && touch_loop.sx>=100 && touch_loop.sx<=260 && touch_loop.sy>=76 && touch_loop.sy<=214 && dt<900){
                    albumwall_drag_cancel();            /* a still touch on the centre cover = tap */
                    if(dt >= 500) albumwall_play();     /* long-press the cover = play the whole album */
                    else          albumwall_open();     /* tap the cover = open the album's track list */
                }
            } else if(back_swipe){
                fprintf(stderr,"BACK swipe sx=%d dx=%d dy=%d dt=%u\n",touch_loop.sx,dx,dy,dt); fflush(stderr);
                /* inside Library, step through its sub-views first; inside Folders, go up its folders */
                if(!(cur==SCR_LIBRARY && library_back()) && !(cur==SCR_FOLDER && folderbrowser_back())) screen_back();
            }
            }
            touch_loop.edge_back = 0; touch_loop.nav_press_ok = 0;   /* every release ends the gesture: rim scroll, seek, overlay and wake releases too */
        }
        if(!touch_loop.shutdown_touch && !consumed) touch_loop.prev_ts = ts;
    }
}

static void touch_report_finished(void)
{
    if(discarding_touch || g_app_pending){
        touch_loop.prev_ts = LV_INDEV_STATE_RELEASED;
        touch_loop.edge_back = touch_loop.nav_press_ok = 0;
        if(!back_touch.down){
            back_touch.owner = BACK_TOUCH_NONE;
            back_touch.consumed = false;
            back_touch.grid_touch = false;
            touch_scroll_restore_chain();
        }
        g_touch_modal_press = 0;
        return;
    }
    if(!back_touch.contact_report) return;
    if(!back_touch.down){
        disc_touch_sample_t sample = back_touch.sample;
        double vx, vy;
        motion_track_velocity(&back_touch.history, &vx, &vy);
        switch(back_touch.retired ? BACK_TOUCH_SUPPRESSED : back_touch.owner){
        case BACK_TOUCH_DRAG:
            screen_backdrag_release(back_touch.real.x, back_touch.real.y, back_touch.report_ms, 0);
            break;
        case BACK_TOUCH_RIM:
            rim_release(sample);
            break;
        case BACK_TOUCH_LIST:
            touch_scroll_lift(sample.time_us, vy, !screen_anim_on(), sample.sequence);
            break;
        case BACK_TOUCH_COVER:
            albumwall_drag_end(sample.time_us, -vx / ALBUMWALL_DRAG_PX_PER_ALBUM);
            break;
        case BACK_TOUCH_NONE:
            screen_backdrag_abort();
            rim_cancel();
            break;
        case BACK_TOUCH_SUPPRESSED:
            break;
        }
        touch_scroll_restore_chain();
    }
    if(back_touch.screen == SCR_EQ){
        if(back_touch.down && lv_indev_get_scroll_obj(g_touch)){
            back_touch.native_scroll = true;
            if(back_touch.changed) frame_clock_activity();
        } else if(!back_touch.down && back_touch.native_scroll){
            frame_clock_native_drag_released();
        }
    }
    touch_legacy_dispatch();
    g_touch_modal_press = 0;
    if(!back_touch.down){
        back_touch.owner = BACK_TOUCH_NONE;
        back_touch.consumed = false;
        back_touch.grid_touch = false;
        back_touch.contact_report = false;
        back_touch.list = NULL;
    }
}

static bool touch_raw_drain(void)
{
    if(g_touch_raw < 0) return false;
    char buffer[512];
    bool any = false;
    ssize_t count;
    while((count = read(g_touch_raw, buffer, sizeof buffer)) > 0) any = true;
    if(count == 0 || (count < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)){
        close(g_touch_raw);
        g_touch_raw = -1;
        if(disc_touch_live(g_touch)) lv_indev_set_mode(g_touch, LV_INDEV_MODE_TIMER);
    }
    return any;
}

static void touch_discard_contacts(void)
{
    discarding_touch = true;
    if(disc_touch_live(g_touch)){
        if(back_touch.down){
            lv_indev_wait_release(g_touch);
            back_touch.owner = BACK_TOUCH_SUPPRESSED;
            back_touch.consumed = true;
        }
        do {
            disc_touch_begin_frame(g_touch);
            disc_touch_read(g_touch);
        } while(disc_touch_deferred_fd(g_touch) >= 0);
    }
    discarding_touch = false;
}

static void touch_return_from_app(void)
{
    touch_raw_drain();
    touch_discard_contacts();
}

static void touch_motion_frame(int64_t now)
{
    lv_obj_t *list = touch_scroll_target();
    bool rim_library = back_touch.owner == BACK_TOUCH_RIM && list && list == library_scroller();
    int32_t previous_y = rim_library ? lv_obj_get_scroll_y(list) : 0;
    touch_scroll_step(now);
    if(rim_library && touch_scroll_target() == list && lv_obj_get_scroll_y(list) != previous_y)
        library_scroll_letter_tick();
    uint32_t sequence = back_touch.visual_sequence;
    lv_obj_t *before = NULL;
    int32_t position_before = sequence ? trace_content_position(&before) : INT32_MIN;
    albumwall_motion_step(now);
    bool was_settling = screen_backdrag_settling();
    screen_backdrag_frame();
    if(was_settling && !screen_backdrag_settling())
        touch_discard_contacts();
    if(sequence){
        lv_obj_t *after;
        int32_t position_after = trace_content_position(&after);
        if(after && before == after && position_before != position_after)
            ftrace_motion_applied(after, position_after, sequence);
        back_touch.visual_sequence = 0;
    }
}

static void touch_filter(lv_indev_t *in, lv_indev_data_t *data, bool interrupted){
    if(interrupted || g_screen_off || discarding_touch || g_app_pending)
        ui_volume_cancel_touch(in);
    back_touch_filter(in, data, interrupted);
}

/* Last.fm: every 1s, feed the current play-state to the watcher (now-playing + scrobble
 * eligibility) and pump the network worker / offline queue. All on the LVGL thread. */
static int cast_confirmed(void);   /* 15c: defined with the Cast wiring */
static int g_cast_media;            /* 15c: tentative declaration; defined with the Cast wiring */
static void lastfm_tick(lv_timer_t *t){
    (void)t; track_state_t raw, st; ipc_get_state(&raw); playback_display_state(&st, &raw);   /* 15c: the Cast track while casting, else an exact copy of raw */
    if(ui_receiver_in_use() || playback_source() == PB_SRC_AIRPLAY)
        lastfm_watch_view(NULL, 0, 0);   /* hold the candidate and suppress pending Now Playing for excluded sources */
    else if(playback_source() == PB_SRC_CAST) lastfm_watch_view(&st, cast_confirmed(), g_cast_media);   /* confirmed by the receiver (cast_tick), never the facade's optimistic play state */
    else lastfm_watch_view(&st, ui_is_playing(), 0);
    lastfm_poll();
}

static int launch_status_get(void);   /* player-launcher verdict; defined with the launch gate below */
/* ---- microSD coldplug worker (native thread) -------------------------------
 * mq_player mounts the card by listening for the DISK 'add' uevent on
 * /sys/block/mmcblk0 (device-verified: re-emitting the PARTITION uevent does
 * nothing). Its Netlink listener isn't bound until ~100s into boot, so it MISSES
 * the already-inserted card's boot-time add event and the library comes up empty
 * until a physical reinsert. This worker re-emits the disk 'add' every few
 * seconds until the card mounts (bounded), then exits - same effect as a reinsert.
 * A native thread (not a shell subprocess) can't be orphaned/reaped ambiguously,
 * runs on every UI generation, and logs observably. */
static int coldplug_mounted(void){
    FILE *m = fopen("/proc/mounts", "r");
    if(!m) return 0;
    char line[512], dev[128], target[128]; int ok = 0;
    while(fgets(line, sizeof line, m)){
        if(sscanf(line, "%127s %127s", dev, target) != 2) continue;
        if(!strcmp(target, "/tmp/sdcard") &&
           (!strcmp(dev, "/dev/mmcblk0p1") || !strcmp(dev, "/dev/mmcblk0"))){ ok = 1; break; }
    }
    fclose(m);
    return ok;
}
static void coldplug_log(const char *msg){
    FILE *f = fopen("/usr/data/coldplug.log", "a");
    if(f){ fprintf(f, "%ld %s\n", (long)time(NULL), msg); fclose(f); }
}
/* Is the mass-storage gadget exporting the card to a USB host (so the host owns /dev/mmcblk0 and a
 * device-side mount would dual-access-corrupt exFAT)? Reads the REAL gadget state, not our g_source_mode
 * mirror - the player can enter a USB mode without going through ui_set_source_mode(). storage_demo is
 * NOT configured at boot (S99usbserial only builds the serial gadget); it appears only when a storage
 * session starts. The stock storage_config.sh sets the LUN backing file BEFORE binding the UDC and blanks
 * the UDC BEFORE clearing the LUN, so a blank UDC alone does NOT prove the card is free - we also check
 * the LUN. Fail-CLOSED: node present but UDC unreadable -> assume exported. */
static int sd_exported_to_host(void){
    const char *udcp = "/sys/kernel/config/usb_gadget/storage_demo/UDC";
    const char *fndir = "/sys/kernel/config/usb_gadget/storage_demo/functions";
    struct stat sb;
    /* FULLY fail-closed: only a confirmed ENOENT counts as "node absent"; any other stat/read failure is
     * ambiguous gadget state -> assume exported. */
    errno = 0; int have_udc = (stat(udcp, &sb) == 0); int udc_err = (!have_udc && errno != ENOENT);
    if(udc_err) return 1;                                       /* ambiguous -> exported */
    if(have_udc){
        FILE *f = fopen(udcp, "r");
        if(!f) return 1;                                        /* present but unreadable -> exported */
        char b[64] = {0}; size_t n = fread(b, 1, sizeof b - 1, f); int rerr = ferror(f) || !feof(f); fclose(f);
        if(rerr) return 1;                                      /* read error -> exported */
        for(size_t i = 0; i < n; i++) if(b[i] > ' ') return 1;  /* UDC bound -> exported */
    }
    /* UDC blank/absent: the LUN backing file is authoritative during the blank-UDC transition windows.
     * The mass-storage function name is path-dependent (RE'd player builder: mass_storage.0; stock
     * storage_config.sh: mass_storage.msg) -> check EVERY mass_storage.* function. A function directory
     * whose LUN file is missing/unreadable is a gadget mid-construction -> ambiguous -> exported. */
    DIR *d = opendir(fndir);
    if(!d) return have_udc || errno != ENOENT;                    /* functions dir genuinely absent -> not exported */
    int exported = 0;
    while(!exported){
        errno = 0;
        struct dirent *e = readdir(d);
        if(!e){ exported = errno != 0; break; }
        if(strncmp(e->d_name, "mass_storage.", 13) != 0) continue;
        char lunp[320]; snprintf(lunp, sizeof lunp, "%s/%s/lun.0/file", fndir, e->d_name);
        FILE *g = fopen(lunp, "r");
        if(!g){ exported = 1; break; }                           /* function present, LUN unreadable -> exported */
        char l[300] = {0}; size_t m = fread(l, 1, sizeof l - 1, g); int rerr = ferror(g) || !feof(g); fclose(g);
        exported = rerr;
        for(size_t i = 0; i < m; i++) if(l[i] > ' ') exported = 1;
    }
    closedir(d);
    return exported;
}
static int storage_media_local(void){
    /* The launch verdict gates EVERY admission path (sd_io_init's callback, sd_io_resume, storage_tick,
     * the play path) - not just the three startup calls. Until the current player's launch is confirmed
     * we must not read the card at all, because we cannot yet know the delete guard is in effect. */
    if(atomic_load(&g_launch_verdict) != 1) return 0;
    return !g_sd_hold && !sd_exported_to_host() && coldplug_mounted();
}
int ui_sd_close_usb_busy(void){
    return g_source_mode == 3 || g_sd_phase != SD_LOCAL || sd_exported_to_host();
}
static int sd_insert_idle_locked(void){
    return access(SD_INSERT_PENDING, F_OK) != 0 && errno == ENOENT;
}
int ui_sd_close_mount_idle(void){
    if(pthread_mutex_trylock(&g_sd_mode_mu) != 0) return 0;
    int idle = sd_insert_idle_locked();
    pthread_mutex_unlock(&g_sd_mode_mu);
    return idle;
}
pw_close_start_t ui_sd_close_reserve_mount(void){
    if(pthread_mutex_trylock(&g_sd_mode_mu) != 0) return PW_CLOSE_BUSY;
    pw_close_start_t result = PW_CLOSE_BUSY;
    if(sd_insert_idle_locked())
        result = sd_close_hold_take() ? PW_CLOSE_READY : PW_CLOSE_HELD;
    pthread_mutex_unlock(&g_sd_mode_mu);
    return result;
}
/* A conservative "possibly exported" result cannot acknowledge our request.
 * Require both a bound controller and the actual card backing file. */
static int storage_host_confirmed(void){
    const char *base = "/sys/kernel/config/usb_gadget/storage_demo";
    char p[512], b[320];
    snprintf(p, sizeof p, "%s/UDC", base);
    FILE *f = fopen(p, "r"); if(!f) return 0;
    size_t n = fread(b, 1, sizeof b - 1, f); int err = ferror(f); fclose(f); b[n] = 0;
    int bound = 0;
    for(size_t i = 0; i < n; i++) if(b[i] > ' ') bound = 1;
    if(err || !bound) return 0;
    snprintf(p, sizeof p, "%s/functions", base);
    DIR *d = opendir(p); if(!d) return 0;
    struct dirent *e; int backed = 0;
    while((e = readdir(d))){
        if(strncmp(e->d_name, "mass_storage.", 13)) continue;
        snprintf(p, sizeof p, "%s/functions/%s/lun.0/file", base, e->d_name);
        f = fopen(p, "r"); if(!f) continue;
        n = fread(b, 1, sizeof b - 1, f); err = ferror(f); fclose(f); b[n] = 0;
        while(n && (b[n-1] == '\n' || b[n-1] == '\r')) b[--n] = 0;
        if(!err && (!strcmp(b, "/dev/mmcblk0") || !strcmp(b, "/dev/mmcblk0p1"))) backed = 1;
    }
    closedir(d);
    return backed;
}
static int uac_bound(void);

/* The paused stock player may keep its PCM. A separate ALSA client can
 * still be playing on another substream while the player's A2 says pause. */
static int ota_pcm_owners_quiet(const char *pattern, const char *player){
    glob_t paths = {0};
    int quiet = glob(pattern, GLOB_ERR, NULL, &paths) == 0;
    for(size_t i = 0; quiet && i < paths.gl_pathc; i++){
        FILE *f = fopen(paths.gl_pathv[i], "r");
        if(!f){ quiet = 0; break; }
        char line[128];
        int have_state = fgets(line, sizeof line, f) &&
            (!strcmp(line, "closed\n") || !strncmp(line, "state: ", 7));
        int running = have_state && !strcmp(line, "state: RUNNING\n");
        int draining = have_state && !strcmp(line, "state: DRAINING\n");
        long owner = 0;
        while(running && fgets(line, sizeof line, f)){
            if(!strncmp(line, "owner_pid", 9)) sscanf(line + 9, " : %ld", &owner);
        }
        quiet = have_state && !draining && !ferror(f);
        fclose(f);
        if(running){
            char exe[64];
            struct stat client, stock;
            snprintf(exe, sizeof exe, "/proc/%ld/exe", owner);
            quiet = quiet && owner > 0 && stat(exe, &client) == 0 &&
                stat(player, &stock) == 0 &&
                client.st_dev == stock.st_dev && client.st_ino == stock.st_ino;
        }
    }
    globfree(&paths);
    return quiet;
}
/* UI-thread snapshot; reuse fail-closed storage ownership and overlay gates. */
int ui_ota_idle(void){
    if(power_chargeoff_active()) return 0;   /* the charge-off dialog owns the screen (system layer) */
    /* Restart and other modal owners use the top layer independently of system.c.
     * Toasts/cursors are noninteractive and must not hold admission closed. */
    lv_obj_t *top = lv_layer_top();
    for(uint32_t i = 0; i < lv_obj_get_child_count(top); i++){
        lv_obj_t *o = lv_obj_get_child(top, (int32_t)i);
        if(!lv_obj_has_flag(o, LV_OBJ_FLAG_HIDDEN) && lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) return 0;
    }
    int scr = screen_current();
    return ui_screen_backlight_on() && !g_manual_sleep && !ui_is_playing() &&
        !ui_receiver_in_use() && !ui_cast_session_active() && playback_source() == PB_SRC_LOCAL &&
        !g_play_pending && ui_get_source_mode() == 0 && uac_bound() == 0 &&
        g_sd_phase == SD_LOCAL && !g_sd_hold &&
        atomic_load(&g_sd_writable) && !atomic_load(&g_sd_quiesce) &&
        atomic_load(&g_launch_verdict) == 1 && !sd_exported_to_host() &&
        !kbinput_active() && !ui_np_overlay_active() && !modes_output_busy() &&
        (!g_touch || lv_indev_get_state(g_touch) != LV_INDEV_STATE_PRESSED) &&
        !lv_anim_count_running() &&
        (scr == SCR_HOME || scr == SCR_SETTINGS || scr == SCR_SETLIST || scr == SCR_SETTING_DETAIL) &&
        ipc_local_playback_quiet() && ota_pcm_owners_quiet(PLAY_PCM_GLOB, "/usr/bin/mq_player");
}

/* 1 bound, 0 absent/unbound, -1 unreadable. OTA needs a definite answer. */
static int uac_bound(void){
    const char *udc = "/sys/kernel/config/usb_gadget/uac_demo/UDC";
    FILE *f = fopen(udc, "r");
    if(!f) return errno == ENOENT ? 0 : -1;
    char b[64] = {0}; size_t n = fread(b, 1, sizeof b - 1, f); int rerr = ferror(f) || !feof(f); fclose(f);
    if(rerr) return -1;
    for(size_t i = 0; i < n; i++) if(b[i] > ' ') return 1;      /* non-blank UDC -> bound */
    return 0;
}
#ifdef DISKOS_TEST_OUTPUTS
int ui_usb_gadget_bound(void){ return uac_bound(); }
#endif
/* M17: detect the source mode from the REAL USB gadget state, not our intent mirror: Storage =
 * storage_demo exported, USB-DAC = uac_demo bound, else no USB gadget (Local; BT sink is
 * gadget-invisible so it reads as Local here). */
int ui_detect_source_mode(void){
    if(sd_exported_to_host()) return 3;
    if(uac_bound() > 0)       return 1;
    return 0;
}
/* May the V2.40 worker direct-mount the card RIGHT NOW? Checked (under g_sd_mode_mu) immediately before
 * EACH mount attempt: absolute cold-boot window (fail-closed on unreadable uptime) AND the card is not
 * exported to a host. Re-evaluated per attempt so a slow first mount can't let a second begin outside the
 * window / after a host grabbed the card. The window matches coldplug_should_run()'s 150s worker-start
 * gate (a 45s cliff here starved first-boot mounts when the S97 install delay pushed mq_ui start past
 * 45s: worker ran but every mount hit "window elapsed" -> SD never mounted). The authoritative host-safety
 * guard is sd_exported_to_host() (fail-closed UDC+LUN); the uptime bound is a belt-and-suspenders proxy. */
static int sd_cold_mount_allowed(void){
    double up = -1.0; FILE *pu = fopen("/proc/uptime", "r");
    if(pu){ if(fscanf(pu, "%lf", &up) != 1) up = -1.0; fclose(pu); }
    /* g_sd_writable==0 means a Storage export is intended/pending (quiesced) - exclude that window even
     * if the gadget has not bound YET, so a mount can't race a queued-but-unexecuted export (M19). */
    return (up >= 0.0 && up <= 150.0 && !sd_exported_to_host() && atomic_load(&g_sd_writable));
}
static void *coldplug_thread(void *arg){
    (void)arg;
    const int direct_sd_mount = fw_needs_direct_sd_mount();
    /* Mount the already-inserted microSD at /tmp/sdcard at COLD boot. V2.09/V2.28: the player's uevent
     * listener mounts it once bound (~100s in); we re-emit the disk 'add' to trigger it. V2.40: the
     * player no longer mounts on that nudge, so we mount the card DIRECTLY. Either way this is ONE-SHOT:
     * we exit as soon as it's mounted and never re-mount (an indefinite writable remounter is unsafe -
     * it could mount during an async Storage->Local transition before the gadget detaches). Non-tethered
     * users - the shipping case - keep the card mounted after this; the tethered "player releases it"
     * case is dev-only. Every mount is under g_sd_mode_mu AND gated on Local mirror + real gadget state
     * (sd_exported_to_host) so we never touch the block device while a USB host owns it. */
    if(coldplug_mounted()) return NULL;            /* already mounted (player did it / warm restart) */
    coldplug_log("coldplug worker start");
    /* Do NOTHING to the card until the player launcher has published its verdict. We start before the
     * player (fiio_init runs mq_ui, sleeps 2s, then the player), so acting on our own checks alone could
     * mount and read the card before the launcher has established whether the delete guard is actually in
     * effect. A failure verdict aborts the worker outright - including the synthetic insert event, which
     * is itself what invokes the stock player's destructive cleanup. No verdict within the window is
     * treated as a failure. This is a background thread, so waiting here never delays the UI. */
    for(int w = 0; ; w++){
        int v = launch_status_get();
        if(v == 1) break;
        if(v == 0){ coldplug_log("launcher reported unprotected/unconfirmed - SD left untouched this boot"); return NULL; }
        if(w >= 40){ coldplug_log("no launcher verdict within 20s - SD left untouched this boot"); return NULL; }
        struct timespec hs = { 0, 500L*1000*1000 }; nanosleep(&hs, NULL);
    }
    /* SD-WIPE SAFETY (2026-09-21): the synthetic disk 'add' makes the stock player run its SD-mount routine,
     * which does "umount /tmp/sdcard; rm -rf /tmp/sdcard" WITHOUT checking the umount - if the card is
     * mounted and busy (our scan/prewarm/playback) that empties the card. The rootfs rm guard defuses the
     * delete; independently we must never create the ordering "event queued -> we direct-mount and read ->
     * event handled". So on direct-mount firmware the worker has two ONE-WAY phases: direct-mount attempts
     * first (no event); only if those fail does it fall back to the event, and once an event has been
     * emitted it NEVER direct-mounts again (a still-queued event could arrive after a later mount). */
    int nudged = 0, events = 0;
    for(int i = 0; i < 120; i++){                  /* ~6 min cap (120 x 3s) covers the ~100s listener */
        if(coldplug_mounted()){
            if(events == 1) unlink(SD_INSERT_PENDING);
            coldplug_log("SD mounted - done");
            return NULL;
        }
        if(g_sd_hold || atomic_load(&g_sd_quiesce)) return NULL;
        pthread_mutex_lock(&g_sd_mode_mu);
        if(!sd_close_hold_present() && ui_get_source_mode() == 0 && !sd_exported_to_host() &&
           !coldplug_mounted() && atomic_load(&g_sd_writable)){
            if(!direct_sd_mount || nudged || i >= 10){
                /* V2.09/V2.28: the player's uevent listener mounts the card (bound ~100s in) - bounded retries,
                 * each only while genuinely unmounted (checked above). V2.40/V2.57: fallback only, after ~30s
                 * of failed direct mounts, and one-way. */
                if(direct_sd_mount && !nudged) coldplug_log("direct mount failed -> falling back to the player's uevent listener (one-way: no more direct mounts)");
                nudged = 1;
                int mark = open(SD_INSERT_PENDING, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
                if(mark >= 0) close(mark);
                if(mark >= 0 || errno == EEXIST){
                    int fd = open("/sys/block/mmcblk0/uevent", O_WRONLY | O_CLOEXEC);
                    if(fd >= 0){
                        ssize_t w = write(fd, "add\n", 4);
                        close(fd);
                        events += mark >= 0 && w == 4 ? 1 : 2;   /* a prior or uncertain event may still be queued */
                    } else if(mark >= 0) unlink(SD_INSERT_PENDING);
                }
            }
            else {                                 /* V2.40/V2.57: direct-mount phase (no event) */
                /* Guard EACH mount attempt with sd_cold_mount_allowed() (absolute cold-boot window + not
                 * exported), re-evaluated per attempt so a slow exfat mount can't let the vfat fallback
                 * begin outside the window or after a host grabbed the card. The window keeps the safety
                 * argument on "early boot, no storage session yet" rather than the check-then-act race
                 * (the stock Storage transition doesn't take g_sd_mode_mu). */
                mkdir("/tmp/sdcard", 0755);
                /* M19: the stock player owns the USB gadget cross-process - g_sd_mode_mu cannot exclude
                 * it, so a mount can still race an export begun in the window after sd_exported_to_host().
                 * Re-check the REAL gadget state AFTER a successful mount: if the card became host-exported,
                 * unmount immediately (fail-closed) rather than dual-access; the one-shot then gives up. */
                const char *mount_message = NULL;
                int mount_errno = 0;
                if(sd_cold_mount_allowed()){
                    if(mount("/dev/mmcblk0p1", "/tmp/sdcard", "exfat", 0, NULL) == 0)
                        mount_message = "SD direct-mounted (V2.40 exfat)";
                    else
                        mount_errno = errno;
                }
                if(!mount_message && sd_cold_mount_allowed()){
                    if(mount("/dev/mmcblk0p1", "/tmp/sdcard", "vfat", 0, "iocharset=utf8") == 0){
                        mount_message = "SD direct-mounted (vfat, iocharset=utf8)";
                    } else {
                        mount_errno = errno;
                        /* EINVAL can also mean the volume failed FAT validation. */
                        if(mount_errno == EINVAL && sd_cold_mount_allowed()){
                            if(mount("/dev/mmcblk0p1", "/tmp/sdcard", "vfat", 0, NULL) == 0)
                                mount_message = "SD direct-mounted (vfat, default charset after iocharset=utf8 returned EINVAL)";
                            else
                                mount_errno = errno;
                        }
                    }
                }
                if(mount_message){
                    if(sd_exported_to_host()){
                        if(umount("/tmp/sdcard") != 0 && umount2("/tmp/sdcard", MNT_DETACH) != 0)
                            coldplug_log("WARNING: post-mount export + unmount BOTH failed (card busy) - possible transient dual-access");
                        else
                            coldplug_log("post-mount export detected -> unmounted, host owns card (one-shot gives up)");
                    } else {
                        coldplug_log(mount_message);
                    }
                    pthread_mutex_unlock(&g_sd_mode_mu); return NULL;
                }
                if(!sd_cold_mount_allowed()){      /* window elapsed / card exported -> give up (one-shot) */
                    pthread_mutex_unlock(&g_sd_mode_mu);
                    coldplug_log("V2.40 SD one-shot: window elapsed or card exported (SD not mounted)");
                    return NULL;
                }
                if(mount_errno){
                    char b[96];
                    snprintf(b, sizeof b, "SD direct-mount failed errno=%d(%s)", mount_errno, strerror(mount_errno));
                    coldplug_log(b);
                }
            }
        }
        pthread_mutex_unlock(&g_sd_mode_mu);
        struct timespec ts = { 3, 0 }; nanosleep(&ts, NULL);
    }
    coldplug_log("coldplug TIMEOUT - SD never mounted");
    return NULL;
}
/* Only nudge on a genuine COLD boot, while the player's SD listener is not yet bound (~first 100s).
 * On a late/bare mq_ui RESTART the listener is long up (a normal insert auto-mounts) AND the device
 * may be in Storage/USB-DAC mode with the card EXPORTED to a USB host - re-emitting the disk 'add'
 * then risks concurrent host/device access + SD corruption. Gate on system uptime (a restart-proof
 * proxy for "cold boot") plus the Local-mode mirror. */
static int coldplug_should_run(void){
    double up = -1.0;
    FILE *u = fopen("/proc/uptime", "r");
    if(u){ if(fscanf(u, "%lf", &up) != 1) up = -1.0; fclose(u); }
    /* fail-closed: an unreadable/malformed uptime is NOT treated as a cold boot (0 would be fail-open,
     * enabling the SD mount on a late restart where the card may be exported to a host). */
    if(up < 0.0 || up > 150.0){ coldplug_log("skip: uptime unreadable or late (not a verified cold boot)"); return 0; }
    if(ui_get_source_mode() != 0){ coldplug_log("skip: not in Local mode (card may be exported to a host)"); return 0; }
    return 1;
}
static void coldplug_start(void){
    sd_theme_seed_start();   /* watch for mounted cards on warm starts too */
    if(g_sd_hold || atomic_load(&g_sd_quiesce) || !coldplug_should_run()) return;
    pthread_t th;
    if(pthread_create(&th, NULL, coldplug_thread, NULL) == 0) pthread_detach(th);
}

/* ---- stock-player launcher prep + SD guard ---------------------------------
 * The stock mount routine ignores failed unmounts before recursive cleanup.
 * Rebuilt images guard /bin/rm itself, plus the first PATH entry, including stock
 * fallback/watchdog launches. Hand-deploys can establish a verified NAND fallback.
 * The launcher verifies protection and resets/reads back persisted local mode
 * itself before exec. Failure holds the launcher instead of starting the player.
 */
#define RMGUARD_ROOTFS     "/opt/diskos/bin"
#define RMGUARD_SYSTEM     "/bin"
#define RMGUARD_FALLBACK   "/usr/data/diskos/bin"
static const char RMGUARD_SCRIPT[] =
    "#!/bin/sh\n"
    "# diskOS SD guard - installed read-only at /opt/diskos/bin/rm and put FIRST in PATH by the boot hook.\n"
    "#\n"
    "# The stock player prepares the card with \"umount /tmp/sdcard\" followed by \"rm -rf /tmp/sdcard\" and never\n"
    "# checks whether the umount succeeded. When the card is busy (still mounted) the delete runs on the\n"
    "# mounted card and empties it. This wrapper refuses any rm whose operand is the card mountpoint or\n"
    "# anything under it, except one exact call described below (stock's update staging folder); the exact\n"
    "# mountpoint gets the stock's legitimate \"remove a stale empty dir\" via a NON-recursive rmdir (EBUSY\n"
    "# while mounted, fine when empty and unmounted). Everything else is passed to the real rm unchanged.\n"
    "# The decision is made before any logging; logging is best-effort and can never\n"
    "# fall through to the real rm. Canonical paths also cover relative paths, repeated slashes,\n"
    "# dot components and symlink aliases. This is a guard for rm, not a block-device write filter.\n"
    "# Logging is evidence, not a prerequisite: it writes to NAND, and the caller here is the stock player\n"
    "# performing its mount cleanup, so a stalled write would stall THAT. Detached and size-capped, it can\n"
    "# never delay the decision above, which has already been made by the time this runs.\n"
    "log_bg() {\n"
    "    { [ -f /usr/data/diskos_rmguard.log ] && [ \"$(/bin/busybox wc -c < /usr/data/diskos_rmguard.log 2>/dev/null)\" -gt 65536 ]; } \\\n"
    "        || echo \"$(/bin/busybox date '+%F %T' 2>/dev/null) $1\" >> /usr/data/diskos_rmguard.log 2>/dev/null\n"
    "}\n"
    "\n"
    "# One exact exception: stock's own update starts with \"rm -rf /tmp/sdcard/SNOWSKY_DISC_update_images\" to\n"
    "# clear the staging folder it downloads or unzips into (plain stock firmware deletes it the same way). If a\n"
    "# failed attempt left that folder behind and the delete is refused, every later update fails. Allowed only as\n"
    "# that exact call: the -rf flag and that one operand; a real directory (not a link) whose canonical path is\n"
    "# itself; the card mounted at /tmp/sdcard; and nothing mounted at or under the folder, so a delete cannot\n"
    "# cross into another filesystem. Any other form, or anything else on the card, falls through to the refusal.\n"
    "staging_ok() {\n"
    "    card=0\n"
    "    while read -r _dev mnt _rest || [ -n \"$mnt\" ]; do\n"
    "        case \"$mnt\" in\n"
    "            /tmp/sdcard) card=1 ;;\n"
    "            /tmp/sdcard/SNOWSKY_DISC_update_images|/tmp/sdcard/SNOWSKY_DISC_update_images/*) return 1 ;;\n"
    "        esac\n"
    "    done < /proc/mounts\n"
    "    [ \"$card\" = 1 ]\n"
    "}\n"
    "if [ \"$#\" = 2 ] && [ \"$1\" = -rf ] && [ \"$2\" = /tmp/sdcard/SNOWSKY_DISC_update_images ] && [ -d \"$2\" ] && [ ! -L \"$2\" ] \\\n"
    "   && [ \"$(/bin/busybox readlink -f -- \"$2\" 2>/dev/null)\" = \"$2\" ] \\\n"
    "   && cd -P /tmp/sdcard && staging_ok && [ . -ef /tmp/sdcard ]; then\n"
    "    log_bg \"allowed: rm $*\" &\n"
    "    exec /bin/busybox rm -rf -- \"${2##*/}\"\n"
    "fi\n"
    "\n"
    "options=1\n"
    "for a in \"$@\"; do\n"
    "    if [ \"$options\" = 1 ]; then\n"
    "        case \"$a\" in --) options=0; continue ;; -*) continue ;; esac\n"
    "    fi\n"
    "    resolved=$(/bin/busybox readlink -f -- \"$a\" 2>/dev/null)\n"
    "    for operand in \"$a\" \"$resolved\"; do\n"
    "    case \"$operand\" in\n"
    "        /tmp/sdcard|/tmp/sdcard/)\n"
    "            /bin/busybox rmdir /tmp/sdcard 2>/dev/null\n"
    "            log_bg \"rmdir-only: rm $*\" &\n"
    "            exit 0 ;;\n"
    "        /|/tmp|/tmp/|/tmp/sdcard/*)\n"
    "            log_bg \"blocked: rm $*\" &\n"
    "            exit 0 ;;\n"
    "    esac\n"
    "    done\n"
    "done\n"
    "exec /bin/busybox rm \"$@\"\n"
    "";
static int rmguard_dir_ok(const char *dir){
    char p[256];
    int n = snprintf(p, sizeof p, "%s/rm", dir);
    if(n < 0 || n >= (int)sizeof p) return 0;
    /* An executable called rm may be the real destructive command. Verify the complete
     * wrapper, including existing fallback copies; a header alone is not sufficient. */
    int fd = open(p, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if(fd < 0) return 0;
    struct stat sb;
    const size_t len = sizeof RMGUARD_SCRIPT - 1;
    int ok = fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode) &&
             sb.st_size == (off_t)len && access(p, X_OK) == 0;
    size_t pos = 0;
    char buf[512];
    while(ok && pos < len){
        size_t want = len - pos;
        if(want > sizeof buf) want = sizeof buf;
        ssize_t got = read(fd, buf, want);
        if(got < 0 && errno == EINTR) continue;
        if(got <= 0 || memcmp(buf, RMGUARD_SCRIPT + pos, (size_t)got) != 0){ ok = 0; break; }
        pos += (size_t)got;
    }
    close(fd);
    return ok && pos == len;
}
/* Publish the fallback guard on /usr/data (tmp + fsync + rename) and VERIFY it (exact content + exec bit). */
static int rmguard_write_fallback(void){
    mkdir("/usr/data/diskos", 0755); mkdir(RMGUARD_FALLBACK, 0755);
    const size_t len = sizeof RMGUARD_SCRIPT - 1;
    char tmp[256], dst[256];
    int nt = snprintf(tmp, sizeof tmp, "%s/.rm.XXXXXX", RMGUARD_FALLBACK);
    int nd = snprintf(dst, sizeof dst, "%s/rm", RMGUARD_FALLBACK);
    if(nt < 0 || nt >= (int)sizeof tmp || nd < 0 || nd >= (int)sizeof dst) return 0;
    /* UI startup and the player launcher may publish concurrently. Each owns its
     * temporary file, then atomically replaces the same verified destination. */
    int fd = mkstemp(tmp);
    if(fd < 0) return 0;
    int ok = fcntl(fd, F_SETFD, FD_CLOEXEC) == 0;
    size_t pos = 0;
    while(ok && pos < len){
        ssize_t w = write(fd, RMGUARD_SCRIPT + pos, len - pos);
        if(w < 0 && errno == EINTR) continue;
        if(w <= 0){ ok = 0; break; }
        pos += (size_t)w;
    }
    if(ok) ok = fchmod(fd, 0755) == 0 && fsync(fd) == 0;
    if(close(fd) != 0) ok = 0;
    if(!ok || rename(tmp, dst) != 0){ unlink(tmp); return 0; }
    int dfd = open(RMGUARD_FALLBACK, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if(dfd < 0) return 0;
    ok = fsync(dfd) == 0;
    close(dfd);
    return ok && rmguard_dir_ok(RMGUARD_FALLBACK);
}
/* Ensure an executable guard exists and PATH starts with its directory. Returns 1 if guarded, 0 if NO
 * guard could be established (caller decides the fail policy). Idempotent; safe to call from the UI and
 * from the launcher. Only mutates PATH of THIS process (and, for the launcher, the exec'd player). */
static int rmguard_ensure(void){
    const char *cur = getenv("PATH");
    if(!cur || !*cur) cur = "/bin:/sbin:/usr/bin:/usr/sbin";
    const char *gdir = NULL;
    if(rmguard_dir_ok(RMGUARD_ROOTFS)) gdir = RMGUARD_ROOTFS;
    else if(rmguard_dir_ok(RMGUARD_SYSTEM)) gdir = RMGUARD_SYSTEM;
    else if(rmguard_dir_ok(RMGUARD_FALLBACK) || rmguard_write_fallback()) gdir = RMGUARD_FALLBACK;
    if(!gdir) return 0;
    size_t glen = strlen(gdir);
    if(strncmp(cur, gdir, glen) == 0 && (cur[glen] == ':' || cur[glen] == '\0')) return 1;
    char np[1024]; int n = snprintf(np, sizeof np, "%s:%s", gdir, cur);
    if(n <= 0 || n >= (int)sizeof np) return 0;
    return setenv("PATH", np, 1) == 0;
}
static int player_config_absent_without_card(void){
    struct stat sb;
    if(stat("/usr/data/fiio/db/sysconfig.db", &sb) == 0 || errno != ENOENT) return 0;
    /* Let stock create its full default schema only with the card removed.
     * A corrupt/unreadable existing database never takes this first-run path. */
    return stat("/sys/class/block/mmcblk0", &sb) != 0 && errno == ENOENT;
}
/* ---- launch outcome, published by the player launcher for the UI ------------------------------
 * On tmpfs, so its lifetime is exactly one boot and it can never carry a stale success into the next.
 * The UI treats "absent" and "unreadable" as NOT safe, so a launcher that never got to publish (crash,
 * deadline, read-only /tmp) keeps diskOS's own SD features off without ever delaying the player. */
#ifndef LAUNCH_STATUS_PATH
#define LAUNCH_STATUS_PATH "/tmp/.diskos_launch_status"
#endif
#ifndef PLAYER_COMM_NAME
#define PLAYER_COMM_NAME "mq_player"   /* what the launcher becomes after exec; overridden by tests */
#endif
#ifndef BOOT_LOG_PATH
#define BOOT_LOG_PATH "/usr/data/diskos_boot.log"
#endif
#ifndef LAUNCH_DEADLINE_S
#define LAUNCH_DEADLINE_S  20      /* hard cap on the WHOLE preparation path before we exec stock */
#endif

/* Invalidate any record from an EARLIER player before we start preparing. Without this, player A's
 * success stays readable while player B is still deciding - and a crash, a deadline or a failed publish
 * would leave A's success standing in for B. */
static void launch_status_invalidate(void){ unlink(LAUNCH_STATUS_PATH); }

static void launch_status_publish(int guard, int local){
    char buf[96];
    int n = snprintf(buf, sizeof buf, "guard=%d local=%d pid=%ld\n", guard, local, (long)getpid());
    if(n <= 0 || n >= (int)sizeof buf) return;
    char tmp[sizeof LAUNCH_STATUS_PATH + 16];
    if(snprintf(tmp, sizeof tmp, "%s.XXXXXX", LAUNCH_STATUS_PATH) >= (int)sizeof tmp) return;
    int fd = mkstemp(tmp);              /* unique: a shared name is unsafe with overlapping writers */
    if(fd < 0) return;
    size_t len = (size_t)n, pos = 0;
    while(pos < len){ ssize_t w = write(fd, buf+pos, len-pos); if(w < 0 && errno == EINTR) continue; if(w <= 0) break; pos += (size_t)w; }
    int ok = (pos == len) && (fchmod(fd, 0644) == 0);
    close(fd);
    if(!ok || rename(tmp, LAUNCH_STATUS_PATH) != 0) unlink(tmp);
}
/* 1 = THIS player's launch was confirmed; 0 = it was reported unprotected/unconfirmed; -1 = not published
 * yet, or published by a player that is no longer the one running.
 *
 * tmpfs gives the record a BOOT lifetime, which is not the same as a PLAYER-GENERATION lifetime: the
 * firmware watchdog can respawn the stock player directly, bypassing our launcher entirely, and that
 * player inherits no verdict. So the recorded pid is verified to still be the live mq_player. Parsing is
 * strict - a substring match would accept "guard=10". */
static atomic_uint g_launch_record_epoch=1;
static void launch_record_invalidate(void){atomic_fetch_add(&g_launch_record_epoch,1);}
static int launch_status_get(void){
    static _Thread_local char cached[96];static _Thread_local ssize_t cached_size;
    static _Thread_local unsigned seen;unsigned epoch=atomic_load(&g_launch_record_epoch);
    char buf[96];ssize_t got=cached_size;
    if(seen!=epoch){
        seen=epoch;
        int fd=open(LAUNCH_STATUS_PATH,O_RDONLY|O_CLOEXEC);
        got=fd<0 ? -1 : read(fd,cached,sizeof cached-1);
        if(fd>=0)close(fd);
        cached_size=got;
    }
    if(got>0)memcpy(buf,cached,(size_t)got);
    if(got <= 0) return -1;
    buf[got] = 0;
    int guard = -1, local = -1, used = -1; long pid = -1;
    /* %n gives the consumed length, so trailing junk ("pid=123junk") is rejected rather than ignored. */
    if(sscanf(buf, "guard=%d local=%d pid=%ld%n", &guard, &local, &pid, &used) != 3) return -1;
    if(used < 0 || guard < 0 || guard > 1 || local < 0 || local > 1 || pid <= 0) return -1;
    for(const char *t = buf + used; *t; t++) if(*t != '\n' && *t != ' ' && *t != '\t') return -1;
    /* identity: the launcher execs INTO the stock player, so the recorded pid is the player's pid */
    char cp[64]; snprintf(cp, sizeof cp, "/proc/%ld/comm", pid);
    int cfd = open(cp, O_RDONLY|O_CLOEXEC);
    if(cfd < 0) return -1;                       /* that player is gone -> no verdict applies */
    char cn[32]; ssize_t cg = read(cfd, cn, sizeof cn - 1); close(cfd);
    if(cg <= 0) return -1;
    cn[cg] = 0;
    char *nl = strchr(cn, '\n'); if(nl) *nl = 0;
    if(strcmp(cn, PLAYER_COMM_NAME) != 0) return -1;  /* pid reused by something else */
    /* A zombie keeps its name, so it would otherwise pass as a live player. */
    { char sp[64]; snprintf(sp, sizeof sp, "/proc/%ld/stat", pid);
      int sfd = open(sp, O_RDONLY|O_CLOEXEC);
      if(sfd < 0) return -1;
      char sb[256]; ssize_t sg = read(sfd, sb, sizeof sb - 1); close(sfd);
      if(sg <= 0) return -1;
      sb[sg] = 0;
      const char *rp = strrchr(sb, ')');                 /* comm can contain spaces; state follows ") " */
      if(!rp || !rp[1] || !rp[2]) return -1;
      if(rp[2] == 'Z' || rp[2] == 'X') return -1;        /* zombie/dead is not a running player */ }
    /* PIN the generation: once a verdict has been accepted, a DIFFERENT player may not inherit it.
     * (A replacement writes its own record, or none at all if the firmware watchdog respawned stock
     * directly - either way this rejects it and the gate timer revokes.) */
    { static long pinned = 0;
      if(pinned == 0) pinned = pid;
      else if(pinned != pid) return -1; }
    return (guard == 1 && local == 1) ? 1 : 0;
}
int ui_sd_close_player(long *pid, unsigned long long *start){
    if(g_sd_hold || atomic_load(&g_launch_verdict) != 1 || launch_status_get() != 1 ||
       route_player_identity(pid, start) != 0) return 0;
    struct stat self, player;
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/ns/mnt", *pid);
    return stat("/proc/self/ns/mnt", &self) == 0 && stat(path, &player) == 0 &&
           self.st_dev == player.st_dev && self.st_ino == player.st_ino;
}
/* Bounded, best-effort APPEND to the boot log. Usable before stderr is redirected (the launcher runs
 * long before that) and it never truncates, so a launcher note survives the UI opening the same file. */
static void boot_note(const char *msg){
    int fd = open(BOOT_LOG_PATH, O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC, 0644);
    if(fd < 0) return;
    (void)write(fd, msg, strlen(msg));
    (void)write(fd, "\n", 1);
    close(fd);
}
/* Local ownership confirmed? Deliberately SEPARATE from the guard check: the two failures are
 * independent, mean different things, and are reported independently (a single boolean lost that). */
static int player_local_mode_confirmed(void){
    /* Check actual host ownership; a saved database mode is not a detach acknowledgement. */
    if(sd_exported_to_host()) return 0;
    if(player_config_absent_without_card()) return 1;
    /* Fresh, bounded reset and read-back in the launcher itself. An old marker from
     * another UI instance cannot authorize this launch, and elapsed time is not success. */
    char *a[] = { "sh", "-c",
        "[ -f /usr/data/fiio/db/sysconfig.db ] && "
        "sqlite3 -cmd '.timeout 3000' /usr/data/fiio/db/sysconfig.db 'UPDATE SYSCONFIG SET WORK_MODE=0 WHERE ID=1 AND WORK_MODE IS NOT 0' && "
        "[ \"$(sqlite3 -cmd '.timeout 3000' /usr/data/fiio/db/sysconfig.db 'SELECT WORK_MODE FROM SYSCONFIG WHERE ID=1')\" = \"0\" ]", NULL };
    if(run_bounded(a, 8000) != 0) return 0;
    return !sd_exported_to_host();
}
/* Normalise signal state before ANY exec. Three separate problems, all of which outlive the exec:
 *  - a pending alarm is INHERITED, so our watchdog could fire inside the program we hand off to;
 *  - alarm(0) does not discard a signal that has ALREADY been generated, so we set SIG_IGN and unblock,
 *    which discards it, before restoring the default;
 *  - SIG_IGN itself is inherited across exec, so the disposition must end at SIG_DFL, and the blocked
 *    mask must be cleared (a handler runs with its own signal blocked, so exec'ing from inside one
 *    would otherwise hand the stock binary a blocked SIGALRM).
 * Every call here is async-signal-safe, so this is valid from a handler as well as the normal path. */
static void handoff_signal_reset(void){
    alarm(0);
    signal(SIGALRM, SIG_IGN);
    sigset_t s; sigemptyset(&s); sigaddset(&s, SIGALRM);
    sigprocmask(SIG_UNBLOCK, &s, NULL);   /* discards an already-generated SIGALRM */
    signal(SIGALRM, SIG_DFL);             /* SIG_IGN would survive the exec */
}
/* The ONE place that hands off to the stock player. Kills any preparation child first: a shell or
 * sqlite left running would otherwise keep mutating state after stock has started. */
static void exec_stock_player(void){
    if(g_bounded_pgid > 0) kill(-(pid_t)g_bounded_pgid, SIGKILL);
    if(g_bounded_pid > 0) kill((pid_t)g_bounded_pid, SIGKILL);   /* the child itself, grouped or not */
    handoff_signal_reset();
    char *pa[2]; pa[0] = (char*)"mq_player"; pa[1] = NULL;
    execv("/usr/bin/mq_player", pa);
    _exit(127);                            /* exec failed: let the watchdog respawn stock */
}
/* Deadline handler. Deliberately does NO I/O: a write to the boot log or to stderr can itself block on
 * the very storage that wedged preparation, which would defeat the whole point of having a deadline. */
static void launch_deadline_exec(int sig){
    (void)sig;
    exec_stock_player();
}
/* HARD RULE (owner constraint, 2026-09-23): this must NEVER prevent the stock player from running.
 * diskOS may switch off its OWN features; it may not take away the user's player or their route back
 * to stock firmware. The earlier version ended in for(;;)pause() while keeping the name mq_player, so
 * the watchdog saw a live player and never respawned stock - a transient database lock could therefore
 * deny the device a player until it was reflashed, and it also broke the "Default UI = Stock" and
 * hold-Vol-Up recovery paths, which only redirect the UI and still route the PLAYER through us.
 *
 * Now: bounded attempts under an overall deadline, publish the outcome for the UI, always fall through
 * to the stock exec. An unprotected launch is NOT claimed to be safe - it is unprotected recovery, and
 * the UI says so - but it is strictly the user's device to run. */
static void player_launch_prepare(void){
    launch_status_invalidate();            /* no earlier player's verdict may stand in for this one */
    { struct sigaction sa; memset(&sa, 0, sizeof sa);
      sa.sa_handler = launch_deadline_exec; sigemptyset(&sa.sa_mask);
      sa.sa_flags = 0;                     /* no SA_RESTART: blocking syscalls return EINTR */
      sigaction(SIGALRM, &sa, NULL); alarm(LAUNCH_DEADLINE_S); }

    int guard = 0, local = 0;
    for(int attempt = 0; attempt < 2; attempt++){
        if(attempt) usleep(250000);        /* one retry for a transient db lock / startup overlap */
        if(!guard) guard = rmguard_ensure();
        if(!local) local = player_local_mode_confirmed();
        if(guard && local) break;
    }
    /* The diagnostics stay INSIDE the deadline. They touch NAND, so a stalled write here would
     * otherwise recreate exactly the failure this deadline exists to prevent: a live launcher that
     * never reaches the stock player. If the alarm fires during them, the handler execs stock and the
     * missing note is the acceptable loss. alarm(0) happens in exec_stock_player(), not here. */
    launch_status_publish(guard, local);
    if(!guard)      boot_note("launcher: SD guard unavailable - stock player launched UNPROTECTED; diskOS SD features held");
    else if(!local) boot_note("launcher: local ownership unconfirmed - stock player launched; diskOS SD features held");
}

/* Start the SD-backed features (first-run scan, cover prewarm) ONLY once the player launcher has
 * confirmed both the delete guard and local ownership. We run before the player, so our own checks
 * passing is not sufficient evidence that the launch was protected. A failure verdict, or no verdict
 * inside the window, holds diskOS's SD features for the boot; it never affects the player. */
static void sd_degraded_notice_cb(lv_timer_t *t){
    (void)t;
    static int reported;
    if(!g_sd_hold || reported) return;
    reported = 1;
    int fd = open("/tmp/.diskos-sd-protection-notice", O_WRONLY|O_CREAT|O_EXCL|O_CLOEXEC, 0600);
    if(fd >= 0) close(fd);
    else if(errno == EEXIST) return;
    ui_toast("SD protection unavailable - library and artwork are off");
}
static void sd_features_gate_cb(lv_timer_t *t){
    static int waited = 0, started = 0, theme_tried = 0;
    int v = launch_status_get();
    if(v < 0 && !started){
        if(++waited < 60) return;                    /* ~30s for a launcher that starts 2s after us */
        v = 0;                                       /* no NAND diagnostic on the UI thread (see below) */
    }
    if(v == 1){
        if(!started){
            started = 1;
            atomic_store(&g_launch_verdict, 1);      /* this OPENS admission: storage_tick resumes leases
                                                      * and runs the first-run scan through its own gate */
            coldplug_start();                        /* auto-mount the already-inserted card */
            ui_art_retry();                          /* a cover asked for before this point failed: ask again */
            ui_start_art_prewarm();
            albumwall_prewarm_seed();
            lv_timer_set_period(t, 5000);            /* keep re-validating, just less often */
        } else if(!theme_tried && screen_current() == SCR_HOME && !g_screen_off && lv_display_get_inactive_time(NULL) > 3000 &&
                  !capp_active() && !scanner_active() && !receiver_theme_blocked() && !modes_output_busy() &&
                  modes_output_route() == OUT_INTERNAL && theme_selection_waiting()){
            theme_tried = 1;                         /* chosen before diskOS kept a copy: once, now the card is open */
            (void)ui_theme_reload("home");
        }
        return;
    }
    /* Negative, OR the player that earned the verdict is gone. The firmware watchdog can respawn the
     * stock player directly, which never runs our launcher and so inherits no verdict - we cannot prove
     * what that replacement did, so this is a ONE-WAY revocation for the rest of the boot. Revoking means
     * closing admission AND stopping work already in flight, not just setting a flag. */
    atomic_store(&g_launch_verdict, 0);
    g_sd_hold = 1;
    atomic_store(&g_sd_writable, 0);
    sd_io_hold();                                    /* no new leases */
    /* Closing admission does NOT stop work already running: a scan holds ONE lease for its whole walk,
     * and prewarm/fallback decoders are deliberately non-cancellable. Both have to be stopped explicitly
     * or they keep reading the card after we have declared it unsafe. */
    scanner_abort();
    art_kill_all();
    g_sd_phase = SD_UNKNOWN;
    g_play_pending = 0;                              /* the pending-playback repair would re-drive the player */
    /* No NAND diagnostic here: this runs on the UI thread with no deadline, and the earlier version forked
     * an unsupervised child for it that kept the UI's identity. The on-screen notice is the report. */
    sd_degraded_notice_cb(NULL);
    lv_timer_del(t);
}

/* ---- boot select record (tests slice between these markers - keep them) ----
 * S96diskos_select writes exactly "diskos\n" or "stock\n". Returns 1 only for a regular, non-symlink file
 * holding exactly those 7 bytes "diskos\n" - the same rule as payload/diskos-selected, the shell reader
 * used by S97 and the boot hook, so the three consumers cannot disagree about one record. (The shell side
 * needs the exact-size rule because BusyBox ash `read` drops NUL bytes.) Missing, unreadable, FIFO/device,
 * wrong size, NUL-containing or any other content is 0 = stock. Non-blocking open so a FIFO planted at the
 * path cannot stall us. */
static int boot_select_is_diskos(const char *path){
    char rec[8] = {0};
    ssize_t n = -1;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if(fd < 0) return 0;
    struct stat st;
    if(fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 7)
        n = read(fd, rec, sizeof rec);
    close(fd);
    return n == 7 && memcmp(rec, "diskos\n", 7) == 0;
}

/* Enforce the record. Anything but a positive diskOS record hands this process to the stock UI, and that
 * is TERMINAL: if the stock exec fails we exit rather than run diskOS against the boot's decision.
 * fiio_init's watchdog then sees no mq_ui and respawns the stock UI by its bare name. */
static void boot_select_enforce(const char *path){
    if(boot_select_is_diskos(path)) return;
    handoff_signal_reset();                  /* exec KEEPS a pending timer AND a blocked mask -
                                              * neither may cross into the stock UI */
    char *sa[2]; sa[0]="mq_ui"; sa[1]=NULL;
    execv("/usr/bin/mq_ui", sa);
    _exit(127);                              /* never fall through into diskOS */
}
/* ---- end boot select record ---- */

/* Apply a theme change: re-launch the UI (same PID, same argv[0]="mq_ui", so the boot watchdog never sees a gap), at
 * `screen` (a deep-link name). The player is a separate process and keeps playing. Refused while a library scan is
 * running (its transaction must finish or roll back first), and while a receiver source is in use (see
 * receiver_theme_blocked). If the exec fails nothing is lost: every fd was only
 * marked close-on-exec, so this process keeps running and can restore the saved choice. */
static void cast_end_for_reload(void);   /* defined with the Cast block */
static struct {
    int pending,n;uint32_t deadline;char screen[64];
    struct {char key[28];int previous;} rollback[8];
} g_theme_reload;
static int theme_reload_defer(const char *screen){
    snprintf(g_theme_reload.screen,sizeof g_theme_reload.screen,"%s",screen ? screen : "home");
    if(!g_theme_reload.pending)g_theme_reload.deadline=lv_tick_get()+15000;
    g_theme_reload.pending=1;
    return 0;
}
static int theme_reload_attempt(const char *screen){
    pw_phase_t phase = power_shutdown_phase();
    if(phase != PW_OFF || shutdown_anim_active()){
        ui_toast(phase == PW_PROTECTED ? "SD access paused." : "Shutting down");
        return -1;
    }
    if(power_sd_children_pending()){
        ui_toast("Finishing SD access. Try again.");
        return -1;
    }
    if(power_chargeoff_active()) return -1;   /* an exec would drop the charge-off dialog and its holds */
    if(rtc_save_children_pending() || capp_bg_ending()){
        ui_toast("Finishing background work. Try again.");
        return -1;
    }
    if(receiver_theme_blocked()){ ui_toast("Return to Local first"); return -1; }
    /* The route mirror is per UI process (modes.c): a re-exec starts on OUT_INTERNAL while the player stays on USB audio
     * (host + VBUS, 0642 5) or SPDIF, and the next play preamble would then send 0666 6 without 0642 0. */
    if(modes_output_busy()){ ui_toast("Switching output - try again"); return -1; }
    if(modes_output_route() != OUT_INTERNAL){ ui_toast("Switch to Internal DAC first"); return -1; }
    if(scanner_active()){ ui_toast("Library scan running - try again when it finishes"); return -1; }
    if (!strcmp(cfg_get_str("theme_trial", ""), "armed") &&
        ui_cast_phase() != 0) {
        ui_toast("Stop beaming before changing theme");
        return -1;
    }
#ifdef DISKOS_AIRPLAY_PROOF
    if(!ap_proof_reload_ready()){ ui_toast("Proof is stopping - try again"); return -1; }
#endif
    if(!sender_reload_ready()){ ui_toast("Beam is stopping - try again"); return -1; }
    if(!wifi_prepare_reload() || !radio_monitor_prepare_reload())return theme_reload_defer(screen);
    if(!sd_theme_seed_reload_begin()) return theme_reload_defer(screen);
    if (setenv("DISKOS_THEME_RELOAD", "1", 1) != 0) {
        sd_theme_seed_reload_end();
        wifi_reload_cancel();
        radio_monitor_reload_cancel();
        ui_toast("Couldn't apply the theme now");
        return -2;
    }
    cast_ui_stop();   /* 17a: no discovery child or worker across the exec */
    cast_end_for_reload();   /* 16b: the receiver is told to STOP (bounded) before the exec drops the session */
    art_kill_all();
    if(g_bounded_pgid > 0) kill(-(pid_t)g_bounded_pgid, SIGKILL);
    if(g_bounded_pid > 0) kill((pid_t)g_bounded_pid, SIGKILL);
    for(int fd = 3; fd < 1024; fd++){ int fl = fcntl(fd, F_GETFD); if(fl >= 0) fcntl(fd, F_SETFD, fl | FD_CLOEXEC); }
    capp_bg_keep();          /* apps in the background go on, and the new UI knows them */
    fflush(stderr);
    handoff_signal_reset();
    char *ua[3]; ua[0] = "mq_ui"; ua[1] = (char *)(screen ? screen : "home"); ua[2] = NULL;
    /* Re-exec the image that is RUNNING (the launcher's verified private copy, or whichever build fell back), never the
     * mutable /usr/data/mq_ui pathname: that could swap a running fallback for the unverified/trial file. /proc/self/exe
     * still works when the running file was unlinked. The boot markers (/tmp/.diskos_run, .diskos_launched) describe this
     * same build, so they are neither rewritten nor re-checked here. A failed exec keeps us running (no path fallback). */
    execv("/proc/self/exe", ua);
    sd_theme_seed_reload_end();
    unsetenv("DISKOS_THEME_RELOAD");
    wifi_reload_cancel(); /* failed exec must release the parked workers */
    radio_monitor_reload_cancel();
    alarm(0);
    ui_toast("Couldn't apply the theme now");
    return -2;
}

int ui_theme_reload(const char *screen)
{
    if (g_theme_reload.pending) return theme_reload_defer(screen);
    return theme_reload_attempt(screen);
}

/* Settings changes retain their original values until the asynchronous barrier
 * has either led to exec or failed. Repeated choices coalesce by setting key. */
int ui_theme_reload_setting(const char *screen,const char *key,int previous){
    int rc=ui_theme_reload(screen);
    if(rc || !g_theme_reload.pending)return rc;
    for(int i=0;i<g_theme_reload.n;i++)if(!strcmp(g_theme_reload.rollback[i].key,key))return 0;
    if(g_theme_reload.n>=8)return -1;
    int i=g_theme_reload.n++;
    snprintf(g_theme_reload.rollback[i].key,sizeof g_theme_reload.rollback[i].key,"%s",key);
    g_theme_reload.rollback[i].previous=previous;
    return 0;
}
int ui_theme_setting_pending(const char *key){
    if(!g_theme_reload.pending || !key) return 0;
    for(int i = 0; i < g_theme_reload.n; ++i)
        if(!strcmp(g_theme_reload.rollback[i].key, key)) return 1;
    return 0;
}
bool ui_theme_reload_pending(void){ return g_theme_reload.pending != 0; }
static void theme_reload_tick(void){
    if(!g_theme_reload.pending)return;
    int result=wifi_reload_result();
    if(result==2 && (int32_t)(lv_tick_get()-g_theme_reload.deadline)<0)return;
    if(result==1 && (int32_t)(lv_tick_get()-g_theme_reload.deadline)<0){
        char screen[64];snprintf(screen,sizeof screen,"%s",g_theme_reload.screen);
        if(theme_reload_attempt(screen)==0)return;
    }else ui_toast(tr("Couldn't apply the theme now"));
    g_theme_reload.pending=0;
    theme_selection_rollback();
    wifi_reload_cancel();radio_monitor_reload_cancel();
    for(int i=0;i<g_theme_reload.n;i++)cfg_set_int(g_theme_reload.rollback[i].key,g_theme_reload.rollback[i].previous);
    g_theme_reload.n=0;
    if(screen_current()==SCR_SETLIST)settings_row_values_refresh();
    else if(screen_current()==SCR_SETTING_DETAIL)setting_detail_refresh();
    ui_clock_refresh();
}
static void player_reconnected(void){
    unsigned gen = ipc_generation();
    if(g_audio_armed && gen == g_audio_gen) return;
    /* Arm the post-restart settle window so BT routing (and the v2.40 local-init) wait out the
     * player's ~7s late-init before sending an output route that it could otherwise overwrite. */
    g_settle_armed = 1; g_settle_gen = gen; g_settle_started = 0;
    /* A player restart stopped the book (the fresh player is idle) while our session is still set -
     * and a stale book-path in the reconnected state could keep book_tick treating it as playing,
     * which suppresses the local re-init (localplayer_workmode_cb bails under an active book) and wedges.
     * END the session WITHOUT flushing: the reconnected state can carry the restarted player's
     * shallow replay position (a valid path + fresh seq, but from the NEW instance), and saving that
     * would clobber a deep bookmark. So force g_book_ckpt_ok=0 before the cancel - BOOK_PROGRESS
     * keeps whatever was last durably saved (normal ~10s checkpoints, and a deliberate seek is saved
     * immediately by ui_book_user_seeked). The resume-aware adoption then restores from that saved
     * bookmark if the book is genuinely still playing. A brief embargo lets stale state settle. */
    if(book_session_active()){
        g_book_ckpt_ok = 0;
        ui_cancel_book_resume();
        g_book_noadopt_until = lv_tick_get() + 4000;
    }
    /* the fresh player defaults to local/analog output, so our "routed to X" cache is stale: clear it
     * before recovering the still-connected speaker
     * via the (settle-deferred) auto-route poll. */
    g_route_mac[0] = 0;
    route_state_remove();
    bt_notify_player_restart();
    ui_reapply_audio(gen);
}

/* ---- Cast handoff wiring (slices 13, 13b). The machine is cast_handoff.c; the pure and host-tested glue is cast_bridge.c; this only
 * executes the machine's actions and feeds it the Disc and the receiver session. Wired: pause, serve + LOAD (approve the file, capability
 * URL, LOAD paused at the captured position), play, remote STOP, HTTP revoke, release (session closed, media server stopped), and the
 * session -> machine events (ready, media, LOAD ok/failed, STOP confirmed, takeover, loss). Still missing: the entry point. Nothing selects a
 * receiver until the picker (slice 17) creates the session, assigns g_ho_sess and sends the select event (see cast_handoff.h), so the
 * machine stays LOCAL and this is one early return per loop. The media server is created on the first serve and stopped on release,
 * all on this (the LVGL) thread. A refusal rolls the handoff back with the Disc left as it is. */
static cast_session *g_ho_sess;
static cb g_cb;
static cb *ho_cb(void){   /* lazy: the SD root is a runtime constant; follows g_ho_sess so the picker only assigns the session */
    if(!g_cb.ops) cb_init(&g_cb, &CB_REAL, SYS_DEV_PATHS.sd_root);
    if(g_cb.sess != g_ho_sess) cb_attach(&g_cb, g_ho_sess);
    return &g_cb;
}
static int ho_x_teardown(void *c){ return modes_local_teardown(((ho *)c)->gen); }
static int ho_x_lock(void *c){ return modes_beam_lock(((ho *)c)->gen); }   /* beam interlock (V2.57, V2.73): see fw_beam_interlock */
static int beam_unlock_admitted(void){
    if(!ui_local_playback_allowed() || ui_receiver_in_use() ||
       modes_output_busy() || AP_PROOF_BUSY()) return 0;
#ifdef DISKOS_TEST_OUTPUTS
    if(modes_output_route() == OUT_USB) return 0;
#endif
    return 1;
}
/* Every beam unlock, the first one at the exit and each retry. V2.73: 0657 8 unloads a song, so it goes out only while the Disc is idle on
 * Local with every PCM closed; a Local start or source change queued since the lock has already released it: nothing left to send. */
static int beam_unlock(void){
    if(fw_beam_lock_report()){
        ipc_source_evidence e; ipc_source_snapshot(&e);
        if(e.lock_released){ modes_beam_lock_forget(); return 0; }
        if(!beam_unlock_admitted() || ui_source_switch_pending() || ui_is_playing() || ui_detect_source_mode() != 0 ||
           !modes_receiver_quiet()) return IPC_SEND_DEFERRED;
    }
    return modes_beam_unlock();
}
static int ho_x_unlock(void *c){ (void)c; return beam_unlock(); }
static int ho_x_pause(void *c){ (void)c; return ipc_send_cmd("0201000C0000"); }   /* a toggle: the machine sends it once, only while playing */
static int ho_x_load(void *c, uint32_t a, const char *p, long ms){   /* c = &g_ho: the machine kept the validated track metadata */
    const ho *h = (const ho *)c;
    return cb_serve_load(ho_cb(), a, p, ms, h->title, h->artist, h->album);
}
static int ho_x_play(void *c){ (void)c; return g_ho_sess ? cast_session_submit(g_ho_sess, CS_OP_PLAY) : -1; }
static int ho_x_stop(void *c){ (void)c; return cb_stop(ho_cb(), ho_attempt(&g_ho)); }
static void ho_x_revoke(void *c){ (void)c; cb_revoke(ho_cb()); }
static void ho_x_release(void *c){ (void)c; if(g_ho_sess) cast_session_close(g_ho_sess); cb_release(ho_cb()); }
static void ho_x_cast(void *c, const pb_cast_state *s){ (void)c; playback_set_cast(s); }
static char g_beam_error[192];
int ui_beam_refuse(const char *reason){
    snprintf(g_beam_error, sizeof g_beam_error, "%s", reason);
    return -1;
}
const char *ui_beam_error(void){ return g_beam_error; }
void ui_beam_clear_error(void){ g_beam_error[0] = 0; }
static void ho_x_msg(void *c, ho_msg m){
    static const char *const T[] = { "", N_("Choose a music track on a readable SD card first."), N_("Couldn't connect. Check the receiver and use the same Wi-Fi, then try again."), N_("SD card is not readable. Restart the Disc and check the card."), N_("Player restarted - try again"),
        N_("Track changed - try again"), N_("Player is busy - try again"), N_("Playback changed on receiver"), N_("Beam connection lost"), N_("Couldn't confirm the receiver stopped"),
        N_("Disc started playing - beam ended"), N_("Source changed - beam ended") };
    (void)c; if(m > 0 && (size_t)m < sizeof T / sizeof T[0]) ui_beam_refuse(T[m]);
}
/* ---- Cast controller wiring (slice 14e1). The runtime under the controller; no user entry point yet (14e2), so it is reachable only once the
 * machine reaches CASTING, which nothing in a shipped build does. cast_ctlw.c owns one worker thread that does the database, file and
 * shuffle work; this block is the LVGL side. Every cast_session_* and cb_* call stays HERE, on the LVGL thread; the worker never makes one.
 * Edges: into CASTING post ENTER once; while CASTING post SNAPSHOT each tick; on ANY exit from CASTING (finish, takeover, loss, SD loss,
 * STOPPING) post LOCAL once (cast_tick is the single exit point). Actions are drained every tick and discarded while not casting. */
static cw *g_cw;
static int g_cast_on, g_cast_player;   /* the machine was CASTING at the last tick; the receiver's playerState */
static int g_cast_stay;                /* 14e2 C1: the controller chose to stay paused (the receiver's old media is being stopped): the per-tick facade refresh must not show it playing */
static int g_cast_stopped;             /* explicit receiver stop: Disc Play must reload */
static double g_cast_time;             /* the owned media's currentTime */
static int g_cast_media;               /* 15c: the receiver media the facade's track is on (the handoff media, then each REPUBLISH's); 0 after STAY_PAUSED */
static int g_cast_conf;                /* 15c: 1 only while the receiver REALLY plays the facade's track: PLAYING (not BUFFERING/PAUSED/IDLE) on g_cast_media and the controller not holding it paused. The one gate for Last.fm and play history */
static int cast_confirmed(void){ return g_cast_conf; }
static uint32_t cw_clock(void){ return lv_tick_get(); }
static void cast_ev(int type, const cs_snapshot *ss, long position_ms){
    cc_ev e; memset(&e, 0, sizeof e); e.type = type; e.position_ms = (int)position_ms;
    if(ss){ e.media_id = ss->media_id; e.player = ss->player; e.idle = ss->idle; e.media_time = ss->media_time; e.load_seq = ss->load_seq; e.load_state = ss->load_state; }
    if(g_cw) (void)cw_post(g_cw, &e);   /* never blocks; a refused SNAPSHOT / NEXT / PREV is a dropped periodic or a busy tap */
}
static const char *cast_toast_text(int id){   /* placeholders: the final strings are slices 15 and 17 */
    static const char *const T[] = { "", N_("Couldn't play that list"), N_("Queue is updating - try again"), N_("Couldn't play this track"), N_("Queue finished"),
                                     N_("This track can't be beamed"), N_("No playable tracks left"), N_("Queue changed") };
    return id > 0 && (size_t)id < sizeof T / sizeof T[0] ? T[id] : NULL;
}
static void cast_publish(const cc_act *a){   /* REPUBLISH / STAY_PAUSED: the facade follows the controller, never resurrects a finished cast */
    const pb_snapshot *f = playback_effective(); pb_cast_state c; const cc_row *r = a->row;
    if(f->source != PB_SRC_CAST) return;
    memset(&c, 0, sizeof c); c.active = 1; c.v = f->v;
    if(r){
        int same = !strcmp(f->v.path, r->path);   /* a LIVE row has no album: keep the known one for the same track, show none for another */
        snprintf(c.v.title, sizeof c.v.title, "%s", r->title); snprintf(c.v.artist, sizeof c.v.artist, "%s", r->artist);
        if(r->album[0]) snprintf(c.v.album, sizeof c.v.album, "%s", r->album); else if(!same) c.v.album[0] = 0;   /* (c.v already holds the known album) */
        snprintf(c.v.path, sizeof c.v.path, "%s", r->path);
        c.v.duration_ms = r->dur_ms; c.v.position_ms = a->kind == CC_A_REPUBLISH || a->kind == CC_A_STOPPED ? a->start_ms : 0;   /* STOPPED: the retained position */
        c.v.queue_pos = a->queue_pos; c.v.queue_len = a->queue_len;
    }
    c.v.playing = a->kind == CC_A_REPUBLISH ? a->playing != 0 : 0;   /* STAY_PAUSED: paused on k */
    playback_set_cast(&c);
}
static void cast_exec(const cw_act *x){
    const cc_act *a = &x->a; cc_ev e; unsigned seq = 0;
    memset(&e, 0, sizeof e);
    switch(a->kind){
    case CC_A_LOAD:
        e.qgen = a->qgen; e.gen = a->gen;
        if(a->row && cb_serve_load_next(ho_cb(), a->row->path, a->start_ms, a->row->title, a->row->artist, a->row->album, &seq) == 0){ e.type = CC_EV_LOAD_STARTED; e.load_seq = seq; }
        else e.type = CC_EV_LOAD_REFUSED;
        (void)cw_post(g_cw, &e);   /* a LOAD result is never dropped */
        break;
    case CC_A_PLAY_AFTER_ADOPT: if(g_ho_sess) (void)cast_session_submit(g_ho_sess, CS_OP_PLAY); break;
    case CC_A_STOPPED: g_cast_media = g_cast_conf = 0; g_cast_stay = g_cast_stopped = 1; cast_publish(a); break;
    case CC_A_REPUBLISH: case CC_A_STAY_PAUSED: g_cast_stopped = 0; g_cast_media = a->kind == CC_A_REPUBLISH ? a->media_id : 0; g_cast_stay = a->kind == CC_A_STAY_PAUSED; cast_publish(a); break;
    case CC_A_TOAST: { const char *t = cast_toast_text(a->toast); if(t) ui_toast(t); break; }
    case CC_A_STOP_MEDIA: if(g_ho_sess) (void)cast_session_stop_media(g_ho_sess); break;   /* NOT cb_stop: that arms the handoff's STOP edge, whose failure would end the cast */
    default: break;
    }
}
static void cast_drain(void){
    cw_act x;
    while(g_cw && cw_take(g_cw, &x)) if(g_cast_on) cast_exec(&x);
}
static int cast_sink(pb_cmd c, long arg){   /* the facade's Cast command path */
    if(!g_cast_on) return -1;
    switch(c){
    case PB_CMD_TOGGLE:
        if(!g_ho_sess) return -1;
        if(g_cast_stopped) return g_cw ? cw_post(g_cw, &(cc_ev){ .type = CC_EV_PLAY }) : -1;
        if(g_cast_player == CS_PL_PLAYING || g_cast_player == CS_PL_BUFFERING) return cast_session_submit(g_ho_sess, CS_OP_PAUSE);
        return g_cast_player == CS_PL_PAUSED ? cast_session_submit(g_ho_sess, CS_OP_PLAY) : -1;
    case PB_CMD_SEEK: return g_ho_sess ? cast_session_seek(g_ho_sess, arg / 1000.0) : -1;
    case PB_CMD_VOLUME:
        return g_ho_sess && arg >= 0 && arg <= VOL_MAX && ui_beam_volume() >= 0
            ? cast_session_volume(g_ho_sess, (double)arg / VOL_MAX, -1) : -1;
    case PB_CMD_NEXT: return g_cw ? cw_post(g_cw, &(cc_ev){ .type = CC_EV_NEXT }) : -1;
    case PB_CMD_PREV: return g_cw ? cw_post(g_cw, &(cc_ev){ .type = CC_EV_PREV, .position_ms = (int)(g_cast_time * 1000.0) }) : -1;
    default: return -1;
    }
}
/* ---- Cast selection (slice 14e2). A selection is resolved to SONG ids HERE, on the LVGL thread, like the local path's mdb_play_pos: one
 * read-only query (a few ms for 3300 songs on the host fixture, see the slice report; the Disc's timing is unmeasured), then cw_post
 * COPIES the ids into the worker's mailbox (never truncated: over CQ_MAX_OCCURRENCES is refused) and the worker builds the queue. Memory
 * peak on this thread: the id array (4 B per song, 13 KiB at 3300) plus the mailbox copy (the same again); both small beside the
 * worker's snapshot (13 B per song) and the old one it replaces. Nothing here sends a /player frame or writes the database. */
static int cast_on(void){ return (playback_source() == PB_SRC_AIRPLAY && g_sender.queue) || (g_cw && g_cast_on && playback_source() == PB_SRC_CAST); }
static int cast_list_type(int t){ return t == 1 || t == 2 || t == 3 || t == 8 || t == 10; }
static int cast_post_select_k(const int *ids, int n, int start, int kind){
    cc_ev e; memset(&e, 0, sizeof e); e.type = CC_EV_SELECT; e.ids = ids; e.n = n; e.start_index = start; e.kind = kind;
    e.mode = cfg_get_int("work_mode", -1);                        /* the mode the user last chose, also while casting (cast_set_mode keeps it) */
    if(e.mode < 0 || e.mode > 4) e.mode = ui_play_mode_now();
    if(start < 0 || start >= n || e.mode < 0 || (playback_source() == PB_SRC_AIRPLAY ? aps_queue_select(g_sender.queue, ids, n, start, e.mode, kind) : cw_post(g_cw, &e)) < 0){ ui_toast("Couldn't play that list"); return 0; }   /* never a silent start at 0 */
    return 1;
}
static int cast_post_select(const int *ids, int n, int start){ return cast_post_select_k(ids, n, start, 0); }
/* tap_id (> 0): the song the user tapped; it must be at the start index, else it is looked up in the list, and a list without it is refused. */
static int cast_select_list(int list_type, const char *name, int pos1, int tap_id){
    int n = mdb_list_song_ids(list_type, name, NULL, 0), r = 0;
    int *ids = n > 0 && n <= CQ_MAX_OCCURRENCES ? malloc((size_t)n * sizeof *ids) : NULL;
    if(ids && mdb_list_song_ids(list_type, name, ids, n) == n){
        r = cast_post_select(ids, n, cw_start_index(ids, n, pos1, tap_id));   /* -1 (the tapped song is not in the list) is refused with a toast */
    } else ui_toast("Couldn't play that list");
    free(ids);
    return r;
}
static int cast_select_favorite(int love_id){
    int n = mdb_favorite_count(), m, start = -1, r = 0;
    int *ids = n > 0 && n <= CQ_MAX_OCCURRENCES ? malloc((size_t)n * 2 * sizeof *ids) : NULL;   /* song ids, then the MY_LOVE ids */
    if(!ids){ ui_toast("Couldn't play that list"); return 0; }
    m = mdb_favorite_ids(ids, ids + n, n);
    for(int i = 0; i < m && love_id > 0; i++) if(ids[n + i] == love_id){ start = i; break; }
    if(start < 0) ui_toast("Couldn't find that song"); else r = cast_post_select(ids, m, start);
    free(ids);
    return r;
}
static int cast_select_plan(const mdb_plan_t *plan, int song_id){
    int pos = mdb_plan_pos(plan, song_id);
    if(plan->list_type != 2 && plan->list_type != 3 && plan->list_type != 5 && plan->list_type != 7 && plan->list_type != 8 && plan->list_type != 10){ ui_toast("Couldn't play that list"); return 0; }
    if(pos < 1){ ui_toast("Couldn't find that song"); return 0; }
    return cast_post_select(plan->ids, plan->count, pos - 1);
}
/* Slice 14g: a playlist is its CUSTOM_PLAYLIST row ids (kind 1, owner decision 77), in the Playlist screen's order. pos1 = the 1-based tapped row; outside the list
 * (or < 1) is refused, never index 0. Shuffle/Play come from the saved work mode (playlistview set it): FULL shuffle start is the worker's. */
static int cast_select_playlist(long pid, int pos1){
    int n = pid > 0 ? mdb_playlist_rows(pid, NULL, 0) : -1, r = 0;
    int *ids = n > 0 && n <= CQ_MAX_OCCURRENCES ? malloc((size_t)n * sizeof *ids) : NULL;
    if(n == 0){ ui_toast("Playlist is empty"); return 0; }
    if(ids && pos1 >= 1 && mdb_playlist_rows(pid, ids, n) == n){
        int start = cw_start_index(ids, n, pos1, 0);
        if(start < 0) ui_toast("Couldn't find that song"); else r = cast_post_select_k(ids, n, start, 1);
    } else ui_toast(ids && pos1 < 1 ? "Couldn't find that song" : "Couldn't play that list");
    free(ids);
    return r;
}
static int cast_select_playlist_occurrence(long pid, long long occurrence){
    int *ids, pos1;
    int n = mdb_playlist_occurrence_rows(pid, occurrence, CQ_MAX_OCCURRENCES,
                                         &ids, &pos1);
    int r = 0;
    if(n < 0){
        ui_toast("Couldn't play that list");
    } else {
        int start = n > 0 ? cw_start_index(ids, n, pos1, 0) : -1;
        if(start < 0) ui_toast("Couldn't find that song");
        else r = cast_post_select_k(ids, n, start, 1);
    }
    free(ids);
    return r;
}
/* the Cast cursor only; set_workmode saves the mode after it was accepted. The local player is not told */
static int cast_set_mode(int mode){
    cc_ev e = {0};
    e.type = CC_EV_MODE;
    e.mode = mode;
    int rc = playback_source() == PB_SRC_AIRPLAY
           ? aps_queue_mode(g_sender.queue, mode) : cw_post(g_cw, &e);
    if(rc < 0) ui_toast("Queue is updating - try again");
    return rc < 0 ? -1 : 0;
}
/* ---- Cast power (slice 16a). Idle hold, sleep-timer expiry and the SD gate, all derived from the machine and the session so a dead session
 * can never leave a permanent hold. */
/* The card is open to Cast only while the Disc's own gate is open AND no Restart / shutdown quiesce is draining it (ui_local_playback_allowed does not
 * see the quiesce). Fed to the machine as sd_ok: when it goes 0 the machine tears the session down at once (HO_MSG_SD: serving revoked, then STOP/release),
 * so a leased serve ends, the sd_io drain completes on its own, and nothing in Cast ever calls sd_io_resume() or declares the card drained. */
static int cast_sd_open(void){ return ui_local_playback_allowed() && !atomic_load(&g_sd_quiesce); }
/* The idle hold: 1 while the machine is CASTING and the session is READY with the receiver playing, buffering or paused, or still reconnecting for at most CAST_LINK_MS since it
 * was last READY; 0 for a terminal session (LOST / FAILED / CLOSED / TAKEN_OVER) or no session. Not the local play state: Last.fm uses g_cast_conf. */
#define CAST_LINK_MS 30000u
static uint32_t g_cast_link;
static int cast_hold_calc(const cs_snapshot *ss, uint32_t now, uint32_t *since){
    if(!ss || ss->state >= CS_LOST){ *since = 0; return 0; }
    if(ss->state == CS_READY && (ss->player == CS_PL_PLAYING || ss->player == CS_PL_BUFFERING || ss->player == CS_PL_PAUSED)){ *since = 0; return 1; }
    if(!*since) *since = now ? now : 1;   /* 0 = none; never ahead of now */
    return (uint32_t)(now - *since) < CAST_LINK_MS;
}
/* Sleep-timer expiry while casting (PAUSE action): pause the RECEIVER through the Cast pause op, then end the session once the receiver reports PAUSED.
 * Bounded by CAST_SLEEP_PAUSE_MS after the pause was queued (the op's own confirm window is 5 s): on timeout the session ends anyway through the normal
 * user-stop path (media STOP, serving revoked, release), so a sleeping listener never keeps a playing receiver. A receiver that is not playing needs no
 * pause and the session ends at once. The Disc's own player is never touched: no local toggle / play / start frame, it stays paused. */
#define CAST_SLEEP_PAUSE_MS 6000u
enum { CSL_SEND = 1, CSL_WAIT, CSL_END };
static int cast_sleep_step(int player, int sent, uint32_t waited_ms){
    if(player != CS_PL_PLAYING && player != CS_PL_BUFFERING) return CSL_END;   /* paused = confirmed; idle / none = nothing to pause */
    if(!sent) return CSL_SEND;
    return waited_ms >= CAST_SLEEP_PAUSE_MS ? CSL_END : CSL_WAIT;
}
static uint32_t g_cast_sleep_since;   /* tick the receiver pause was queued; 0 = none waiting */
static int g_cast_end;                /* ask ho_tick to end the session through HO_EV_STOP (consumed there) */
void ui_cast_end_request(void){ g_cast_end = 1; }   /* 16b: an explicit local output selection ends Cast first (modes.c waits for LOCAL) */
/* 1 = Cast owns this loop's sleep decision (expired while casting with the pause action, or a pause is being confirmed); 0 = the Disc's own path decides.
 * The shutdown action is never taken here: it goes through power_shutdown_request, whose quiesce closes cast_sd_open(). */
static int cast_sleep_tick(int action){
    if(!g_cast_on){ g_cast_sleep_since = 0; return 0; }
    if(!g_cast_sleep_since){
        if(!g_sleep_ms || action != POWER_SLEEP_PAUSE || lv_tick_elaps(g_sleep_start) < g_sleep_ms) return 0;
        if(cast_sleep_step(g_cast_player, 0, 0) == CSL_SEND){
            if(!g_ho_sess || cast_session_submit(g_ho_sess, CS_OP_PAUSE) != 0) return 1;   /* not queued: stay armed, retry next loop */
            g_cast_sleep_since = lv_tick_get() ? lv_tick_get() : 1;
        } else { fprintf(stderr, "Cast end request reason=sleep timer\n"); g_cast_end = 1; }
        g_sleep_ms = 0; cfg_set_int("sleep_idx", 0);   /* disarmed once the pause is queued or nothing needed pausing */
        return 1;
    }
    if(cast_sleep_step(g_cast_player, 1, lv_tick_elaps(g_cast_sleep_since)) == CSL_END){ fprintf(stderr, "Cast end request reason=sleep timer\n"); g_cast_sleep_since = 0; g_cast_end = 1; }
    return 1;
}
static void cast_tick(const track_state_t *st, const cs_snapshot *ss){
    static unsigned seek_failures;
    if(ho_get(&g_ho) != HO_CASTING || !ss){
        if(g_cast_on){ g_cast_on = 0; cast_ev(CC_EV_LOCAL, NULL, 0); }
        seek_failures = 0;
        g_cast_media = g_cast_conf = g_cast_stopped = 0; ui_set_cast_played(0);
        power_set_hold(POWER_HOLD_CAST, 0); g_cast_link = 0; g_cast_end = 0;   /* 16a: a pending sleep end dies with the session */
        g_cast_player = CS_PL_NONE;   /* 17b: a finished session leaves no stale PAUSED for the next one's status */
        cast_drain();
        return;
    }
    if(ss->seek_failures != seek_failures){ seek_failures = ss->seek_failures; ui_np_seek_refused(); }
    g_cast_player = ss->player; g_cast_time = ss->media_time;
    if(!g_cast_on){
        g_cast_on = 1; g_cast_stay = g_cast_stopped = 0; g_cast_media = ss->media_id;   /* the handoff media is the facade track's */
        int pm = ui_play_mode_now();
        if(!g_cw){ cast_ctl_deps d; cw_deps_sd(&d, SYS_DEV_PATHS.sd_root, HO_LOAD_MS + HO_MEDIA_MS); g_cw = cw_start(&d, cw_clock); cw_set_ui(g_cw); }   /* (14f: Up Next talks to it) load budget: the handoff's LOAD + media windows */
        if(g_cw && pm >= 0){
            cc_ev e; memset(&e, 0, sizeof e); e.start_ms = (int)g_ho.pos; e.media_id = ss->media_id; e.dur_ms = (int)g_ho.dur; e.was_playing = g_ho.was_playing;
            (void)cw_post_enter(g_cw, &e, pm, st->pos_id, g_ho.path);
        } else ui_toast("Couldn't play that list");   /* unknown play mode or no worker: the handoff's one track keeps playing */
    } else cast_ev(CC_EV_SNAPSHOT, ss, 0);
    if(!g_cast_stay && ss->media_id && (ss->player == CS_PL_PLAYING || ss->player == CS_PL_BUFFERING || ss->player == CS_PL_PAUSED)){   /* facade play state + position */
        const pb_snapshot *f = playback_effective(); pb_cast_state c;
        if(f->source == PB_SRC_CAST){ memset(&c, 0, sizeof c); c.active = 1; c.v = f->v; c.v.playing = ss->player != CS_PL_PAUSED; c.v.position_ms = (long)(ss->media_time * 1000.0); playback_set_cast(&c); }
    }
    cast_drain();
    g_cast_conf = !g_cast_stay && ss->media_id > 0 && ss->media_id == g_cast_media && ss->player == CS_PL_PLAYING;   /* after the drain: a REPUBLISH of this tick is already in */
    ui_set_cast_played(g_cast_conf);
    power_set_hold(POWER_HOLD_CAST, cast_hold_calc(ss, lv_tick_get(), &g_cast_link));   /* 16a: receiver playing, buffering or paused; else bounded (cast_hold_calc) */
}
/* The receiver entry: what the picker (cast_ui.c, via ui_cast_pick_request) reaches from ho_tick. Replaces the previous (finished) session, starts a session to ONE explicit address, assigns
 * g_ho_sess and posts HO_EV_SELECT. The machine decides; a refusal leaves it LOCAL and the session is dropped again. */
static int cast_pick(const char *host, int port, int replace, const ho_local *l, const ho_sink *k){
    cast_session_cfg c; cast_session *s = NULL;
    if(ui_receiver_in_use()){ ui_beam_refuse("Receiver source is in use. Select Local in Audio Source first."); return -1; }   /* a receiver started after the request was posted: refused before pausing, a session or any frame */
    if(aps_sender_active(&g_sender) || g_sender_pending) return ui_beam_refuse("Another output is busy. Stop beaming first.");
    if(AP_PROOF_BUSY()){ ui_beam_refuse("Proof is running - cancel it first"); return -1; }   /* one owner of the machine and of power_set_hold */
    if(modes_output_busy()){ ui_beam_refuse("Another output is busy. Wait for the output switch, then try again."); return -1; }   /* 16b carry-over: an output switch is settling */
#ifdef DISKOS_TEST_OUTPUTS
    if(modes_output_route() == OUT_USB) return ui_beam_refuse("Switch to Internal DAC first");
#endif
    if(l && l->path && mdb_is_book_path(l->path)){ ui_beam_refuse("Audiobooks cannot be beamed. Choose a music track."); return -1; }   /* 15c, owner decision 77: a playing book is never handed off; before any session exists, so nothing leaks and the machine stays LOCAL */
    if(!ui_cast_keys_ok()){ ui_beam_refuse("Volume keys must use Adjust Volume to beam"); return -1; }   /* 16b: a stock key must not start local audio behind the receiver; refused before any session exists, the setting is never rewritten */
    if(!cast_sd_open()) return ui_beam_refuse("SD card is not readable. Restart the Disc and check the card.");
    if(!l || !l->have_track) return ui_beam_refuse("Choose a music track on the Disc first.");
    if(g_ho_sess){
        cs_snapshot old;
        cast_session_snapshot(g_ho_sess, &old);
        if(old.state == CS_CONNECTING || old.state == CS_LAUNCHING || old.state == CS_READY){
            ui_beam_refuse("Couldn't connect. Check the receiver and use the same Wi-Fi, then try again.");
            return -1;
        }
    }
    memset(&c, 0, sizeof c); c.host = host; c.port = port; c.replace = replace;
    c.launch_ms = 8000; c.connect_ms = 6000; c.load_ms = 10000; c.confirm_ms = 5000; c.close_ms = 3000; c.ping_ms = 5000; c.dead_ms = 15000;   /* load_ms < the controller's 17 s */
    if(cast_session_start(&s, &c) != RT_OK){ ui_beam_refuse("Couldn't connect. Check the receiver and use the same Wi-Fi, then try again."); return -1; }
    if(g_ho_sess){ cast_session *old = g_ho_sess; g_ho_sess = NULL; (void)ho_cb(); cast_session_free(old); }   /* ho_cb() detaches the bridge first */
    g_ho_sess = s;
    ho_event ev = { HO_EV_SELECT, ho_attempt(&g_ho), l, host, 0 };
    ho_step(&g_ho, lv_tick_get(), &ev, k);
    if(ho_get(&g_ho) == HO_LOCAL){ g_ho_sess = NULL; (void)ho_cb(); cast_session_free(s); return -1; }
    return 0;
}
/* ---- 17a: the picker's request (cast_ui.c). It posts ONE explicit receiver; ho_tick, which holds the machine's local and sink views, starts it through
 * cast_pick, once, and only while the machine is LOCAL. ui_cast_phase: 0 no session, 1 connecting or ending (also while a request waits), 2 beaming. */
static struct { char host[48]; int port, pend; } g_pickreq;
static char g_beam_dev[64];   /* 17b: the receiver's name for every screen (cast_ui.h); set by the picker's tap, dropped by ho_tick once no session and no request exist */
void ui_cast_set_device(const char *name){ snprintf(g_beam_dev, sizeof g_beam_dev, "%s", name ? name : ""); }
const char *ui_cast_device(void){ return g_beam_dev; }
int ui_cast_paused(void){ if(aps_sender_active(&g_sender)) return g_sender.view.active && !g_sender.view.v.playing; return ho_get(&g_ho) == HO_CASTING && g_cast_player == CS_PL_PAUSED; }   /* decision 86: playing and buffering are "Beaming", only PAUSED is "Paused" */
int ui_cast_pick_request(const char *host, int port){
    if(aps_sender_active(&g_sender) || g_sender_pending) return ui_beam_refuse("Another output is busy. Stop beaming first.");
    if(ui_receiver_in_use()){ ui_beam_refuse("Receiver source is in use. Select Local in Audio Source first."); return -1; }   /* a receiver source holds the player: refused before any request exists */
    if(!ui_cast_keys_ok()) return ui_beam_refuse("Set press, double press and long press to Adjust Volume in Settings > Controls.");
    if(!host || !*host || strlen(host) >= sizeof g_pickreq.host || port < 1 || port > 65535 || g_pickreq.pend || ho_get(&g_ho) != HO_LOCAL) return ui_beam_refuse("Beam is busy. Wait, then try again.");
    ui_beam_clear_error(); g_sender.error = 0;
    snprintf(g_pickreq.host, sizeof g_pickreq.host, "%s", host); g_pickreq.port = port; g_pickreq.pend = 1;
    return 0;
}
/* A repeated filename is still a fresh load when a new complete A2 arrives. */
static unsigned beam_local_report(void){
    track_state_t report; unsigned serial, toggle, after;
    (void)ipc_resume_snapshot(&report, &serial, &toggle, &after);
    return serial;
}
static int beam_local_ready(unsigned before, const pb_view *view, int id){
    track_state_t report; unsigned serial, toggle, after;
    return ipc_resume_snapshot(&report, &serial, &toggle, &after) &&
        serial != before && report.have_track && report.player_confirmed && !report.provisional && report.state == 0 &&
        !strcmp(report.path, view->path) && (!id || (report.pos_id_valid && report.pos_id_raw == (uint64_t)id));
}
/* Explicit return only: sleep, reload and output teardown never start Local. */
static struct { int pending, id, ord; unsigned generation, report_serial, attempt, stop_seq, transport; uint32_t deadline, probe_at; pb_view view; } g_cast_return;
int ui_cast_return(void){
    if(playback_source() != PB_SRC_CAST || !g_cast_on || !g_ho_sess || g_cast_return.pending) return -1;
    cs_snapshot ss; cast_session_snapshot(g_ho_sess, &ss);
    if(ss.state != CS_READY || !ss.media_id || ss.media_id != g_cast_media) return ui_beam_refuse("Receiver position is unavailable. Try again.");
    g_cast_return.view = playback_effective()->v;
    g_cast_return.view.position_ms = (long)(ss.media_time * 1000.0);
    cw_view v; g_cast_return.id = g_cast_return.ord = 0;
    if(cw_view_get(g_cw, &v) && v.src == CQ_SRC_LIVE && v.cnt){
        g_cast_return.id = v.id[0]; g_cast_return.ord = v.occ[0] + 1;
    }
    g_cast_return.generation = ipc_generation();
    g_cast_return.attempt = ho_attempt(&g_ho);
    g_cast_return.stop_seq = ss.stop_seq + (ss.stop_state == CS_JOB_PENDING ? 0u : 1u);
    fprintf(stderr, "Cast end request reason=return to Disc\n");
    g_cast_return.pending = 1; ui_cast_end_request(); return 0;
}
static void cast_return_tick(const track_state_t *st){
    (void)st;
    if(!g_cast_return.pending) return;
    if(ho_attempt(&g_ho) != g_cast_return.attempt){ g_cast_return.pending = 0; return; }
    if(ipc_generation() != g_cast_return.generation){ g_cast_return.pending = 0; ui_beam_refuse("Player restarted. Press play to continue."); return; }
    if(g_cast_return.pending == 1){
        if(ho_get(&g_ho) != HO_LOCAL) return;
        g_cast_return.pending = 0;
        cs_snapshot ss; cast_session_snapshot(g_ho_sess, &ss);
        if(ss.stop_seq != g_cast_return.stop_seq || ss.stop_state != CS_JOB_OK){ ui_beam_refuse("Receiver stop was not confirmed. Stop it before playing on Disc."); return; }
        if(!cast_sd_open() || ui_receiver_in_use() || local_start_refuse()){ ui_beam_refuse("Disc playback is unavailable. Check the card and Audio Source."); return; }
        int started = g_cast_return.id
            ? mdb_queue_row_valid(g_cast_return.id, g_cast_return.ord, g_cast_return.view.path) == 1 && ui_queue_jump(g_cast_return.id) == 0
        /* cast_return_tick, final operand of the ternary */
        : ipc_reserved_slot_ready() &&
          mdb_reserved_slot_set(g_cast_return.view.path) && ui_play_list(5, "", 1);
        if(!started){ ui_beam_refuse("Couldn't start playback. Choose the track on the Disc."); return; }
        /* Stock handles 0100 before 0103; do not wait for an A2 poll. */
        if(ui_seek_to(g_cast_return.view.position_ms) < 0) ui_beam_refuse("Couldn't seek. Try again on the Disc.");
        else ui_np_hold_return(g_cast_return.view.path, g_cast_return.view.position_ms);
        g_cast_return.pending = 2; g_cast_return.deadline = lv_tick_get() + 5000;
        g_cast_return.report_serial = beam_local_report();
        g_cast_return.transport = ipc_transport_seq();
        /* The load may report paused before it begins playing. Ask for fresh
         * state until ready; ordinary position frames do not refresh A2. */
        ipc_send_probe("02020008"); g_cast_return.probe_at = lv_tick_get() + 250;
        fprintf(stderr, "Cast return: position=%ld id=%d ord=%d report=%u\n", g_cast_return.view.position_ms, g_cast_return.id, g_cast_return.ord, g_cast_return.report_serial);
    } else if(ipc_transport_seq() != g_cast_return.transport){
        g_cast_return.pending = 0;
    } else if((int32_t)(lv_tick_get() - g_cast_return.deadline) >= 0){
        track_state_t report; unsigned serial, toggle, after;
        int valid = ipc_resume_snapshot(&report, &serial, &toggle, &after);
        fprintf(stderr, "Cast return timeout: report=%u before=%u valid=%d track=%d state=%d id=%d want=%d path=%d\n", serial, g_cast_return.report_serial, valid, report.have_track, report.state, report.pos_id, g_cast_return.id, !strcmp(report.path, g_cast_return.view.path));
        g_cast_return.pending = 0; ui_beam_refuse("Couldn't resume playback. Choose the track on the Disc.");
    } else if(beam_local_ready(g_cast_return.report_serial, &g_cast_return.view, g_cast_return.id)){
        g_cast_return.pending = 0;
    } else if((int32_t)(lv_tick_get() - g_cast_return.probe_at) >= 0){
        ipc_send_probe("02020008"); g_cast_return.probe_at = lv_tick_get() + 250;
    }
}
int ui_cast_phase(void){ if(g_sender_pending || aps_sender_active(&g_sender)) return g_sender.phase == APSS_RUNNING && ho_get(&g_ho) == HO_CASTING ? 2 : 1; return g_pickreq.pend ? 1 : ho_get(&g_ho) == HO_LOCAL ? 0 : ho_get(&g_ho) == HO_CASTING ? 2 : 1; }
static void ho_tick(const track_state_t *st, int playing);
/* Once per loop: the player's last a607 report for the machine's V2.73 lock proof (cast_handoff.h ho_note_mode). A mode 2 that was
 * there when the lock was queued is not its answer. */
static void ho_note_a607(void){
    ipc_source_evidence e; ipc_source_snapshot(&e);
    ho_note_mode(&g_ho, fw_beam_lock_report(), e.generation,
                 !e.valid || (e.mode == 2 && e.sequence <= e.lock_sequence) ? -1 : e.mode, e.sequence);
}
/* 16b: theme reload re-execs the UI, which drops the session without a media STOP. Ask the normal user-stop path to end it and pump the machine
 * (the same ho_tick the main loop runs) until it is LOCAL, for at most CAST_RELOAD_MS (the machine's own STOP wait is HO_STOP_MS = 4 s); then exec regardless. */
#define CAST_RELOAD_MS 3000u
static void cast_end_for_reload(void){
    if(ho_get(&g_ho) == HO_LOCAL) return;
    fprintf(stderr, "Cast end request reason=reload\n");
    uint32_t t0 = lv_tick_get(); g_cast_end = 1;
    while(ho_get(&g_ho) != HO_LOCAL && lv_tick_elaps(t0) < CAST_RELOAD_MS){ track_state_t st; ipc_get_state(&st); ho_tick(&st, g_playing); usleep(20000); }
}
#ifdef DISKOS_AIRPLAY_PROOF
/* ---- AirPlay proof (slice P1). airplay_probe.c supervises a FAKE helper through g_ho (so the 16b routing, output and key guards read it) with
 * explicit dispatch: no Cast status is faked, and while it runs ho_tick returns before the Cast branch, so cast_tick cannot clear its
 * power_set_hold. Cast and the proof exclude each other (cast_pick / ui_cast_pick_request refuse while this is active). The surface is one
 * private button (start / Cancel) and the stock PIN keyboard; it exists only in this build. */
#ifndef AIRPLAY_PROOF_HELPER
#define AIRPLAY_PROOF_HELPER "/usr/data/diskos_airplay_probe"
#endif
static int ap_x_pause(void){ return ipc_send_cmd("0201000C0000"); }
static int ap_x_busy(void){   /* the same test cast_pick uses before it replaces a session: a live session or a waiting request */
    cs_snapshot ss;
    if(g_pickreq.pend) return 1;
    if(!g_ho_sess) return 0;
    cast_session_snapshot(g_ho_sess, &ss);
    return ss.state == CS_CONNECTING || ss.state == CS_LAUNCHING || ss.state == CS_READY;
}
static void ap_x_say(ho_msg m){ ho_x_msg(NULL, m); }
static const ap_cfg AP_CFG = { AIRPLAY_PROOF_HELPER, NULL, ap_x_pause, ap_x_busy, ap_x_say, NULL, 0, 0, 0, 0, modes_local_teardown };
static ho_local ap_local(const track_state_t *st, int playing){
    ho_local l = { st->have_track, playing, modes_pcm_quiet(), cast_sd_open(), ipc_generation(), st->playback_token,
                   st->position_ms, st->duration_ms, st->path, st->title, st->artist, st->album, ui_get_source_mode() };
    return l;
}
static void ap_proof_cancel(void){ if(ap_active(&g_ap)) ap_cancel(&g_ap, lv_tick_get()); }
static int ap_proof_reload_ready(void){
    if(!ap_active(&g_ap)) return 1;
    ap_cancel(&g_ap, lv_tick_get());
    return 0;
}
static void ap_proof_sleep_check(void){ if(g_sleep_ms && lv_tick_elaps(g_sleep_start) >= g_sleep_ms) ap_proof_cancel(); }   /* the sleep timer ends it; screen-off alone does not */
static void ap_pin_done(const char *t){ if(!t || ap_pin(&g_ap, t) < 0) ap_proof_cancel(); }
static lv_obj_t *g_ap_lbl;
static void ap_btn_cb(lv_event_t *e){
    if(lv_event_get_code(e) != LV_EVENT_CLICKED) return;
    if(ap_active(&g_ap)){ ap_proof_cancel(); return; }
#ifdef DISKOS_TEST_OUTPUTS
    if(modes_output_route() == OUT_USB){ ui_toast("Switch to Internal DAC first"); return; }
#endif
    track_state_t st; ipc_get_state(&st);
    ho_local l = ap_local(&st, g_playing);
    if(modes_output_busy() || (l.path && mdb_is_book_path(l.path)) || !ui_cast_keys_ok()){ ui_toast("Proof can't start now"); return; }   /* the same 16b guards as cast_pick */
    if(ap_start(&g_ap, lv_tick_get(), &l) < 0) ui_toast("Proof can't start now");
}
static void ap_surface_cb(lv_timer_t *t){
    (void)t; lv_label_set_text(g_ap_lbl, ap_active(&g_ap) ? "Cancel" : "AP proof");
    if(ap_pin_wanted(&g_ap) && !kbinput_active()) kbinput_open("TV PIN", NULL, ap_pin_done);
}
static void ap_proof_init(void){
    ap_init(&g_ap, &g_ho, &AP_CFG);
    lv_obj_t *b = lv_button_create(lv_layer_top());
    lv_obj_remove_style_all(b); lv_obj_set_size(b, 90, 32); lv_obj_align(b, LV_ALIGN_BOTTOM_MID, 0, -6); lv_obj_set_style_radius(b, 16, 0);
    lv_obj_set_style_bg_color(b, TC(SURFACE_RAISED), 0); lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    ui_on(b, ap_btn_cb, LV_EVENT_CLICKED, NULL, "airplay.proof", UI_CORE);
    g_ap_lbl = lv_label_create(b); lv_obj_center(g_ap_lbl);
    lv_timer_create(ap_surface_cb, 250, NULL);
}
static int ap_proof_dispatch(const track_state_t *st, int playing){   /* 1 = the proof owns this loop; Cast cannot start alongside it */
    if(!ap_active(&g_ap)){ power_set_hold(POWER_HOLD_AIRPLAY, 0); return 0; }
    if(g_pickreq.pend){ g_pickreq.pend = 0; ui_toast("Proof is running - cancel it first"); }   /* a picker request posted meanwhile must not start when the proof ends */
    ho_local pl = ap_local(st, playing);
    if(g_cast_end){ g_cast_end = 0; ap_proof_cancel(); }   /* an explicit local output selection ends it first */
    ap_tick(&g_ap, lv_tick_get(), &pl);
    if(!ap_active(&g_ap)){ power_set_hold(POWER_HOLD_AIRPLAY, 0); return 0; }
    power_set_hold(POWER_HOLD_AIRPLAY, 1);   /* retained through child termination and released only after reap */
    return 1;
}
#endif
/* Production sender integration. UI thread owns the shared handoff. */
static int sender_pause(void){ return ipc_send_cmd("0201000C0000"); }
static void sender_say(ho_msg msg){ if(!g_sender.error) ho_x_msg(NULL, msg); }
static void sender_notice(pb_cmd command){ ui_toast(command == PB_CMD_VOLUME ? "Receiver volume is unavailable" : "Could not change playback"); }
static int sender_sink(pb_cmd cmd, long arg){
    if(cmd == PB_CMD_VOLUME){
        if(arg < 0 || arg > VOL_MAX) return -1;
        arg = arg * 100 / VOL_MAX;
    }
    return aps_sender_command(&g_sender, cmd, arg);
}
int ui_airplay_queue_view(cw_view *v){ return aps_queue_view(g_sender.queue, v); }
int ui_airplay_queue_edit(uint32_t gen, int occ, unsigned operation){ return aps_queue_edit(g_sender.queue, gen, occ, operation); }
int ui_airplay_queue_jump(uint32_t gen, int occ){ return aps_queue_jump(g_sender.queue, gen, occ); }
int ui_airplay_active(void){ return aps_sender_active(&g_sender) || g_sender_pending; }
int ui_airplay_pin_wanted(void){ return g_sender.pin_wanted; }
unsigned ui_airplay_attempt(void){ return g_sender.serial; }
int ui_airplay_pin_submit(unsigned attempt, const char *pin){ return attempt == g_sender.serial ? aps_sender_pin(&g_sender, pin) : -1; }
void ui_airplay_clear_error(void){ g_sender.error = 0; ui_beam_clear_error(); }
int ui_airplay_rate(void){ return g_sender.rate; }
int ui_airplay_bits(void){ return g_sender.bits; }
int ui_airplay_volume(void){ return g_sender.have_volume ? g_sender.volume : -1; }
int ui_beam_volume(void){
    if(playback_source() == PB_SRC_AIRPLAY) return ui_airplay_volume();
    if(playback_source() != PB_SRC_CAST || !g_ho_sess) return -1;
    cs_snapshot s; cast_session_snapshot(g_ho_sess, &s);
    unsigned known = CM_LEVEL | CM_MUTED;
    return s.state == CS_READY && (s.volume.present & known) == known
        ? (int)(s.volume.level * 100 + 0.5) : -1;
}
int ui_airplay_volume_query(void){ return aps_sender_volume_query(&g_sender); }
int ui_airplay_error(void){ return g_sender.error; }
int ui_airplay_pick_request(const rd_receiver *target){
    if(!target || target->protocol == RD_CAST) return ui_beam_refuse("Receiver is unavailable. Search again.");
    if(!ui_cast_keys_ok()) return ui_beam_refuse("Set press, double press and long press to Adjust Volume in Settings > Controls.");
    if(ui_receiver_in_use()) return ui_beam_refuse("Receiver source is in use. Select Local in Audio Source first.");
    if(ui_cast_phase() || modes_output_busy()) return ui_beam_refuse("Another output is busy. Stop beaming or wait for the output switch.");
#ifdef DISKOS_TEST_OUTPUTS
    if(modes_output_route() == OUT_USB) return ui_beam_refuse("Switch to Internal DAC first");
#endif
    if(!cast_sd_open()) return ui_beam_refuse("SD card is not readable. Restart the Disc and check the card.");
    ui_beam_clear_error(); g_sender.error = 0;
    g_sender_target = *target; g_sender_pending = 1; return 0;
}
int ui_airplay_can_forget(void){
    return !ui_cast_phase() && g_sender.target.stable_id &&
        (g_sender.error == APS_ERR_VERIFY || g_sender.error == APS_ERR_REMOVED || g_sender.error == APS_ERR_PIN);
}
int ui_airplay_forget(void){
    if(!ui_airplay_can_forget()) return -1;
    g_sender_target = g_sender.target; g_sender.forget_next = 1; g_sender.error = 0; ui_beam_clear_error(); g_sender_pending = 1; return 0;
}
static int sender_reload_ready(void){
    g_sender_pending = 0;
    if(!aps_sender_active(&g_sender)) return 1;
    aps_sender_cancel_reason(&g_sender, lv_tick_get(), "reload"); return 0;
}
static struct { int pending, id, ord, force; uint32_t deadline, probe_at; unsigned generation, report, transport; pb_view view; } g_sender_return;
/* V2.57 dispatcher tables 0x6db9b0 / 0x6dba00, handlers 0x4e74ec,
 * 0x4e7510, 0x4e7370, 0x4e7678, 0x4e760c, 0x4e7594.
 * Read the kernel's already classified gestures. Never infer intent from a714:
 * route changes and player metadata can also report Local volume. */
static int sender_key_direction(unsigned type, unsigned code, int value){
    if(type != EV_KEY || (value != 1 && value != 2)) return 0;
    if(code == 251 || code == 263 || code == 266) return 1;
    if(code == 252 || code == 262 || code == 267) return -1;
    return 0;
}
static int g_key_fd=-1;
static unsigned g_volume_keys;   /* real volume presses/repeats, independent of player reports */
/* The Disc's physical play/pause key while beaming (Cast and AirPlay). With the interlock held the stock player ignores the key, so
 * the press is exactly one receiver toggle and nothing else; a refused toggle only says so, it never falls back to Local. Before
 * the lock is proven (HO_PAUSING) the beam is cancelled instead: the stock handler may already have acted. */
static void beam_playpause_key(void){
    switch(ho_key_route(&g_ho, fw_beam_interlock())){
    case HO_KEY_REMOTE: {
        int rc = aps_sender_active(&g_sender) ? aps_sender_command(&g_sender, PB_CMD_TOGGLE, 0) : cast_sink(PB_CMD_TOGGLE, 0);
        if(rc < 0) sender_notice(PB_CMD_TOGGLE);
        power_note_input(); break; }
    case HO_KEY_ABORT:
        if(aps_sender_active(&g_sender)) aps_sender_cancel_reason(&g_sender, lv_tick_get(), "play key during handoff");
        else ui_cast_end_request();   /* ho_tick ends the Cast session through HO_EV_STOP */
        break;
    default: break;
    }
}
static int sender_keys(void){
    static int dropped, tried, fence; static unsigned attempt;
    static uint32_t retry_at;
    static pb_source last_source;
    pb_source source = playback_source();
    unsigned current = source == PB_SRC_CAST ? ho_attempt(&g_ho) : g_sender.serial;
    int active = source == PB_SRC_CAST
        ? g_cast_on && g_ho_sess && ho_get(&g_ho) == HO_CASTING
        : aps_sender_active(&g_sender);
    /* Keep one reader in Local too. Reports cannot identify a physical press,
     * especially at a volume limit. Source changes only fence remote relaying. */
    if(attempt != current || last_source != source) fence = 1;
    int relay = active && !fence;
    attempt = current; last_source = source;
    if(g_key_fd < 0 && (!tried || (int32_t)(lv_tick_get() - retry_at) >= 0)){
        tried = 1; retry_at = lv_tick_get() + 5000u;
        if(fw_beam_volume_keys()){
            for(int i = 0; i < 8 && g_key_fd < 0; i++){
                char path[80], name[32]; snprintf(path, sizeof path, "/sys/class/input/event%d/device/name", i);
                FILE *f = fopen(path, "r"); if(!f) continue;
                int got = fgets(name, sizeof name, f) != NULL; fclose(f);
                if(!got || (strcmp(name, "x2000_key\n") && strcmp(name, "x2000_key"))) continue;
                snprintf(path, sizeof path, "/dev/input/event%d", i); g_key_fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
            }
        }
    }
    if(g_key_fd < 0) return 0;
    /* The device kernel uses the 32-bit timeval ABI, independent of musl time_t. */
    struct { uint32_t sec, usec; uint16_t type, code; int32_t value; } ev[16];
    ssize_t n = read(g_key_fd, ev, sizeof ev);
    if(n < 0 && errno == EAGAIN){ fence = 0; return 1; }
    if(n < 0 && errno == EINTR) return 1;
    if(n <= 0 || n % sizeof ev[0]){
        close(g_key_fd); g_key_fd = -1; dropped = 0; fence = 1;
        retry_at = lv_tick_get() + 5000u;
        return 0;
    }
    for(size_t i = 0; i < (size_t)n/sizeof ev[0]; i++){
        if(ev[i].type == EV_SYN){
            if(ev[i].code == SYN_DROPPED) dropped = 1;
            else if(ev[i].code == SYN_REPORT) dropped = 0;
            continue;
        }
        if(ho_key_is_press(ev[i].type, ev[i].code, ev[i].value)){   /* value 0 / 2 and codes 268 / 269 never reach this */
            folderbrowser_cancel_pending();
            ipc_note_external_transport();   /* the player toggles on its own: battery drain evidence waits QUIET */
            modes_output_external_transport();   /* an output switch must not resume or reroute over it */
#ifdef DISKOS_TEST_OUTPUTS
            if(!modes_output_busy() && !modes_usb_playback_ready()) continue;
#endif
            if(!dropped && !fence) beam_playpause_key();
            continue;
        }
        int direction = sender_key_direction(ev[i].type, ev[i].code, ev[i].value);
        if(dropped || !direction) continue;
        power_note_input();
        g_volume_keys++;
        if(relay && (source == PB_SRC_AIRPLAY || source == PB_SRC_CAST)){
            int rc = source == PB_SRC_AIRPLAY ? aps_sender_volume_step(&g_sender, direction)
                : ui_beam_volume() < 0 ? -1 : cast_session_volume_step(g_ho_sess, direction);
            if(rc < 0) sender_notice(PB_CMD_VOLUME);
            if(ui_screen_backlight_on()) ui_show_volume(0);
        }
    }
    return 1;
}
int ui_airplay_can_return(void){ return g_sender.view.active && !aps_sender_active(&g_sender); }
int ui_airplay_return_single(void){ return g_sender.view.active && !g_sender.local_id; }
int ui_airplay_return(void){
    if(!g_sender.view.active || g_sender_return.pending) return -1;
    g_sender_return.view = g_sender.view.v; g_sender_return.id = g_sender.local_id;
    g_sender_return.ord = g_sender.local_ord; g_sender_return.pending = 1;
    g_sender_return.force = !aps_sender_active(&g_sender) && g_sender.error == APS_ERR_STOP;
    aps_sender_cancel_reason(&g_sender, lv_tick_get(), "return to Disc"); return 0;
}
static int sender_dispatch(const track_state_t *st, int playing){
    uint32_t now = lv_tick_get();
    if(g_sender_pending){
        g_sender_pending = 0;
#ifdef DISKOS_TEST_OUTPUTS
        if(modes_output_route() == OUT_USB){
            ui_beam_refuse("Switch to Internal DAC first");
            return 0;
        }
#endif
        ho_local local = { st->have_track, playing, modes_pcm_quiet(), cast_sd_open(), ipc_generation(), st->playback_token,
            st->position_ms, st->duration_ms, st->path, ipc_display_title(st), st->artist, st->album, ui_get_source_mode() };
        if(ui_receiver_in_use() || modes_output_busy() || !ui_cast_keys_ok() || AP_PROOF_BUSY() ||
           ho_get(&g_ho) != HO_LOCAL || g_pickreq.pend || mdb_is_book_path(st->path) || aps_sender_begin(&g_sender, &g_sender_target, &local, now))
            ui_beam_refuse(ui_receiver_in_use() ? "Receiver source is in use. Select Local in Audio Source first." :
                modes_output_busy() ? "Another output is busy. Wait for the output switch, then try again." :
                !ui_cast_keys_ok() ? "Set all volume keys to Adjust Volume in Settings > Controls." :
                !cast_sd_open() ? "SD card is not readable. Restart the Disc and check the card." :
                mdb_is_book_path(st->path) ? "Audiobooks cannot be beamed. Choose a music track." :
                "Couldn't start beaming. Check the receiver and output, then try again.");
        else ui_cast_set_device(g_sender_target.name);
    }
    if(aps_sender_active(&g_sender)){
        ho_local local = { st->have_track, playing, modes_pcm_quiet(), cast_sd_open(), ipc_generation(), st->playback_token,
            st->position_ms, st->duration_ms, st->path, ipc_display_title(st), st->artist, st->album, ui_get_source_mode() };
        if(g_sender.phase == APSS_PREPARING){
            g_sender.pos_id = st->pos_id; g_sender.mode = ui_play_mode_now();
        }
        if(g_cast_end){ g_cast_end = 0; aps_sender_cancel_reason(&g_sender, now, "output end request"); }
        if(g_pickreq.pend) g_pickreq.pend = 0;
        aps_sender_tick(&g_sender, &local, now);
        static unsigned last_skipped, last_unsupported, last_changed;
        if(g_sender.queue_changed != last_changed){ if(g_sender.queue_changed) ui_toast("Queue changed"); last_changed = g_sender.queue_changed; }
        if(g_sender.unsupported_choice != last_unsupported){
            if(g_sender.unsupported_choice) ui_toast("This track can't be beamed");
            last_unsupported = g_sender.unsupported_choice;
        }
        if(g_sender.skipped != last_skipped){
            if(g_sender.skipped){ char note[160]; snprintf(note, sizeof note, tr("Skipped %u unsupported tracks"), g_sender.skipped); ui_toast(note); }
            last_skipped = g_sender.skipped;
        }
    }
    static int last_volume = -2; int volume = ui_beam_volume();
    if(volume != last_volume){ last_volume = volume; ui_refresh_remote_volume(); }
    power_set_hold(POWER_HOLD_AIRPLAY, aps_sender_active(&g_sender));
    if(!aps_sender_active(&g_sender) && g_sender_return.pending){
        if(g_sender_return.pending == 1){
            g_sender_return.pending = 0;
            if(!g_sender.stop_confirmed && !g_sender_return.force) ui_toast("TV stop was not confirmed");
            else if(!cast_sd_open() || ui_receiver_in_use() || local_start_refuse()) ui_toast("Disc playback is unavailable");
            else {
                int started;
                if(g_sender_return.id){
                    started = mdb_queue_row_valid(g_sender_return.id, g_sender_return.ord, g_sender_return.view.path) == 1 &&
                              ui_queue_jump(g_sender_return.id) == 0;
                } else {
                    /* Explicit single-track choice. Stock's type-5 slot cannot
                     * preserve arbitrary order or duplicate occurrences. */
        /* sender_dispatch, the single-track return branch */
        started = ipc_reserved_slot_ready() &&
                  mdb_reserved_slot_set(g_sender_return.view.path) && ui_play_list(5, "", 1);
                }
                if(!started) ui_toast("Couldn't start playback");
                else {
                    /* Stock handles 0100 before 0103; do not wait for an A2 poll. */
                    if(ui_seek_to(g_sender_return.view.position_ms) < 0) ui_toast("Couldn't seek - try again");
                    else ui_np_hold_return(g_sender_return.view.path, g_sender_return.view.position_ms);
                    track_state_t ready; unsigned toggle, after_report;
                    g_sender_return.pending = 2; g_sender_return.deadline = now + 5000;
                    g_sender_return.generation = ipc_generation();
                    g_sender_return.transport = ipc_transport_seq();
                    /* Reloading the same track does not change path_seq. Wait
                     * for a complete player report received after the start. */
                    ipc_resume_snapshot(&ready, &g_sender_return.report, &toggle, &after_report);
                    ipc_send_probe("02020008"); g_sender_return.probe_at = now + 250;
                    fprintf(stderr, "AirPlay return: position=%ld id=%d ord=%d report=%u\n", g_sender_return.view.position_ms, g_sender_return.id, g_sender_return.ord, g_sender_return.report);
                }
            }
        } else if(ipc_generation() != g_sender_return.generation){
            g_sender_return.pending = 0; ui_toast("Player restarted - press play");
        } else if(ipc_transport_seq() != g_sender_return.transport){
            g_sender_return.pending = 0;
        } else if((int32_t)(now - g_sender_return.deadline) >= 0){
            track_state_t report; unsigned serial, toggle, after;
            int valid = ipc_resume_snapshot(&report, &serial, &toggle, &after);
            fprintf(stderr, "AirPlay return timeout: report=%u before=%u valid=%d track=%d state=%d id=%d want=%d path=%d\n", serial, g_sender_return.report, valid, report.have_track, report.state, report.pos_id, g_sender_return.id, !strcmp(report.path, g_sender_return.view.path));
            g_sender_return.pending = 0; ui_toast("Couldn't start playback");
        } else {
            track_state_t ready; unsigned report, toggle, after_report;
            if(ipc_resume_snapshot(&ready, &report, &toggle, &after_report) &&
               report != g_sender_return.report && ready.have_track && ready.player_confirmed &&
               !ready.provisional && ready.player_generation == g_sender_return.generation && ready.state == 0 &&
               !strcmp(ready.path, g_sender_return.view.path) &&
               (!g_sender_return.id || (ready.pos_id_valid && ready.pos_id_raw == (uint64_t)g_sender_return.id))){
                g_sender_return.pending = 0;
            } else if((int32_t)(now - g_sender_return.probe_at) >= 0){
                ipc_send_probe("02020008"); g_sender_return.probe_at = now + 250;
            }
        }
    }
    return aps_sender_active(&g_sender);
}

/* A refused or deferred interlock release (cast_handoff.h) is retried here while the machine is LOCAL. */
static void beam_unlock_retry(void){
    if(!beam_unlock_admitted()) return;
    const ho_sink k = { &g_ho, ho_x_pause, ho_x_load, ho_x_play, ho_x_stop, ho_x_revoke, ho_x_release, ho_x_cast, ho_x_msg, ho_x_teardown,
                        fw_beam_interlock() ? ho_x_lock : NULL, fw_beam_interlock() ? ho_x_unlock : NULL };
    ho_unlock_retry(&g_ho, lv_tick_get(), &k);
}
static void ho_tick(const track_state_t *st, int playing){
    cast_return_tick(st);
    beam_unlock_retry();
    if(ho_get(&g_ho) == HO_LOCAL && !g_pickreq.pend){ if(!*ui_beam_error() && !ui_airplay_error()) g_beam_dev[0] = 0; cast_tick(st, NULL); return; }   /* 17b: no session and no request: no device name either */
    const ho_sink k = { &g_ho, ho_x_pause, ho_x_load, ho_x_play, ho_x_stop, ho_x_revoke, ho_x_release, ho_x_cast, ho_x_msg, ho_x_teardown,
                        fw_beam_interlock() ? ho_x_lock : NULL, fw_beam_interlock() ? ho_x_unlock : NULL };
    const ho_local l = { st->have_track, playing, modes_pcm_quiet(), cast_sd_open(), ipc_generation(), st->playback_token,
                         st->position_ms, st->duration_ms, st->path, st->title, st->artist, st->album, ui_get_source_mode() };
    ho_event ev = { HO_EV_LOCAL, ho_attempt(&g_ho), &l, NULL, 0 };
    ho_step(&g_ho, lv_tick_get(), &ev, &k);
    if(g_pickreq.pend){ g_pickreq.pend = 0; if(ho_get(&g_ho) == HO_LOCAL) (void)cast_pick(g_pickreq.host, g_pickreq.port, 0, &l, &k); }
    if(!g_ho_sess){ cast_tick(st, NULL); return; }
    cs_snapshot ss; cast_session_snapshot(g_ho_sess, &ss);
    ho_evtype t[CB_EV_MAX];
    int n = cb_events(ho_cb(), &ss, ho_attempt(&g_ho), t);
    if(ss.state == CS_BUSY) t[n++] = HO_EV_REMOTE_LOST;
    for(int i = 0; i < n; i++){ ev.type = t[i]; ev.local = &l; ev.owned = 1; ev.attempt = ho_attempt(&g_ho); ho_step(&g_ho, lv_tick_get(), &ev, &k); }
    if(g_cast_end){ g_cast_end = 0; ev.type = HO_EV_STOP; ev.owned = 1; ev.attempt = ho_attempt(&g_ho); ho_step(&g_ho, lv_tick_get(), &ev, &k); }   /* 16a: the sleep timer's end, after the confirmed pause */
    if(ss.state == CS_BUSY) ui_beam_refuse("Receiver is in use. Stop the other app on it, then try again.");
    cast_tick(st, &ss);   /* after the machine's step: the edge into CASTING and every exit from it */
}
/* The player announced its power-off: end a Cast / AirPlay session now (the card is closed first by the quiesce). Main loop only. */
void ui_power_beams_end(void){
    ui_cast_end_request();
    if(aps_sender_active(&g_sender)) aps_sender_cancel_reason(&g_sender, lv_tick_get(), "player power-off");
}
/* The player closed playback (charge-off mode): a queued beam start or Return to Disc must not start it again behind the
 * "Playback is off" dialog once the receiver has stopped. The sender and Cast controllers keep ticking so their stop and
 * cleanup still finish. */
void ui_power_playback_closed(void){
    g_pickreq.pend = 0;
    g_sender_pending = 0;
    g_sender.forget_next = 0;
    g_cast_return.pending = 0;
    g_sender_return.pending = 0;
    route_loss_invalidate_seek();   /* no saved seek or route resume is owed to a closed player */
    if(g_rxsw.active && g_rxsw.target == RECEIVER_SOURCE_AIRPLAY && g_rxsw.step < 2)
        receiver_recover();         /* an unfinished receiver start would pause / switch a closed player */
    ui_power_beams_end();
}
static bool theme_boot_read_begin(void)
{
    if (g_sd_hold || g_sd_phase != SD_LOCAL || launch_status_get() != 1)
        return false;
    atomic_store(&g_launch_verdict, 1);
    if (sd_io_resume()) return true;
    atomic_store(&g_launch_verdict, -1);
    return false;
}

static void theme_boot_read_end(bool opened)
{
    if (!opened) return;
    sd_io_hold();
    atomic_store(&g_launch_verdict, -1);
}

static int sleep_pause_local(void){
#ifdef DISKOS_TEST_OUTPUTS
    return modes_usb_sleep_pause();
#else
    return ipc_send_cmd("0201000C0000");
#endif
}

int main(int argc, char **argv){
    int worker_status;
    if(aps_worker_dispatch(argc, argv, &worker_status)) return worker_status;
    if(storerun_dispatch(argv, &worker_status)) return worker_status;
    if(sd_close_worker_dispatch(argc, argv, &worker_status, ui_sd_close_usb_busy)) return worker_status;
    /* Arm the boot watchdog BEFORE anything else - in particular before the argv dispatch and the
     * stock-UI selection below. Those read /usr/data and /dev/mem, so they can block; until now they
     * ran with no deadline at all, and a hang there took away the user's route to the stock firmware
     * with no recovery but a reflash. On timeout the handler _exit()s, fiio_init's `pgrep -x mq_ui`
     * misses us, and its watchdog relaunches the bare name - which resolves to the STOCK UI. So a wedge
     * here now ends up in stock rather than nowhere. Re-armed again below for the init phase proper. */
    { struct sigaction al; memset(&al,0,sizeof al);
      al.sa_handler = boot_alarm_handler; sigemptyset(&al.sa_mask); al.sa_flags = 0;
      sigaction(SIGALRM,&al,NULL); alarm(45); }
#ifdef DISKOS_DIAG_FBMARK
    /* DIAGNOSTIC: paint the framebuffer magenta the instant our main() runs, so a hung boot can be
     * told apart by eye: WHITE (rcS done) but no magenta => our binary never reached main(); magenta
     * but no real UI => we reached main() and died during init. Never ship. */
    system("/bin/sh /etc/diag_fb.sh magenta");
#endif
    /* argv[0] dispatch for the read-only fiio_init watchdog.
     * busybox `pgrep -x NAME` matches the FULL cmdline (argv[0]), not comm, and
     * the watchdog greps bare "mq_ui"/"mq_player". fiio_init launches the override
     * with FULL paths (/usr/data/mq_ui, /usr/data/mq_player) -> pgrep -x never
     * matches -> it kills us and respawns stock. So normalise argv[0] to the bare
     * name the watchdog expects:
     *   - invoked as .../mq_player (the player symlink -> this binary): exec the
     *     real stock player with argv[0]="mq_player".
     *   - invoked as anything other than exactly "mq_ui": re-exec self with
     *     argv[0]="mq_ui" so `pgrep -x mq_ui` matches. */
    {   const char *a0 = (argv[0] && argv[0][0]) ? argv[0] : "mq_ui";
        const char *slash = strrchr(a0,'/');
        const char *base = slash ? slash+1 : a0;
        if(strcmp(base,"mq_player")==0){
            if(strcmp(a0,"mq_player") != 0){
                /* argv strings are writable. Normalize before any safe hold,
                 * without re-opening a NAND pathname that could disappear. */
                size_t old_len = strlen(argv[0]);
                memmove(argv[0], "mq_player", sizeof "mq_player");
                memset(argv[0] + sizeof "mq_player", 0, old_len + 1 - sizeof "mq_player");
            }
            player_launch_prepare();   /* verified guard + fresh local-mode confirmation */
            exec_stock_player();       /* single handoff: child cleanup + signal normalisation + exec */
        }
        if(strcmp(a0,"mq_ui")!=0){
            char *ua[3]; ua[0]="mq_ui"; ua[1]=(argc>1?argv[1]:NULL); ua[2]=NULL;
            handoff_signal_reset();         /* the pending 45s timer must not cross into the new image */
            execv("/proc/self/exe", ua);    /* the running image (same bytes), not a mutable path; fall through and run if exec fails */
            alarm(45);                      /* exec failed: we keep running, so re-arm */
        }
    }
    /* Boot-default UI + Vol-Up override: CONSUME the boot's one decision, never re-sample it.
     * S96diskos_select read /usr/data/boot_default_stock and the Vol-Up pin once, before any diskOS code
     * ran, and wrote exactly "diskos" or "stock" to /tmp/.diskos_boot_select (tmpfs: this boot only).
     * We used to sample the pin again here, which could disagree with S96: default Stock + Vol-Up held
     * selected diskOS at S96, the user let go while S97 ran, and we switched back to Stock.
     * FAILURE POLICY matches S96/S97/the boot hook: only a positive "diskos" record runs diskOS; missing,
     * unreadable, non-regular or malformed means stock. The read is non-blocking and tmpfs-only, and the
     * 45s boot watchdog above is already armed if anything here stalls. */
    {
        /* Diagnostic, gated behind /usr/data/volup_dbg so a release image logs nothing by default. */
        FILE *bl = (access("/usr/data/volup_dbg", F_OK) == 0) ? fopen("/usr/data/volup_boot.log", "a") : NULL;
        if(bl){
            fprintf(bl, "boot select record run_diskos=%d\n", boot_select_is_diskos("/tmp/.diskos_boot_select"));
            fclose(bl);
        }
        boot_select_enforce("/tmp/.diskos_boot_select");
    }
    /* Boot diagnostics: route BOTH stdout and stderr through ONE fd (dup2) so they
     * share a file offset and don't clobber each other; line-buffered so the last
     * step before a crash is flushed. Truncates each launch (boot launch is what
     * we care about; avoids unbounded NAND growth). */
    /* APPEND, so a launcher note written before this point survives; rotate once when it grows past a
     * cap rather than truncating on every launch (which lost the previous boot AND the launcher's lines). */
    { struct stat lb; if(stat("/usr/data/diskos_boot.log", &lb) == 0 && lb.st_size > 256*1024)
          freopen("/usr/data/diskos_boot.log", "w", stderr);
      else freopen("/usr/data/diskos_boot.log", "a", stderr); }
    dup2(fileno(stderr), fileno(stdout));
    setvbuf(stdout, NULL, _IOLBF, 0);
    setvbuf(stderr, NULL, _IOLBF, 0);
    { static char altstk[32768];   /* run the handler on its own stack so a stack-overflow crash can still report */
      stack_t ss; ss.ss_sp = altstk; ss.ss_size = sizeof altstk; ss.ss_flags = 0; sigaltstack(&ss, NULL);
      struct sigaction sa; memset(&sa, 0, sizeof sa);
      sa.sa_sigaction = crash_log; sa.sa_flags = SA_SIGINFO | SA_ONSTACK; sigemptyset(&sa.sa_mask);
      sigaction(SIGSEGV,&sa,NULL); sigaction(SIGBUS,&sa,NULL);
      sigaction(SIGABRT,&sa,NULL); sigaction(SIGFPE,&sa,NULL);
      sa.sa_handler = healthy_stop; sa.sa_flags = 0;
      sigaction(SIGTERM,&sa,NULL); sigaction(SIGINT,&sa,NULL); }
    /* Boot-hang backstop: if we don't reach the main loop + first paint within
     * BOOT_DEADLINE_S, SIGALRM _exit()s us so fiio_init respawns a fresh mq_ui
     * (an alive-but-hung mq_ui is invisible to its `pgrep -x` watchdog). The
     * ceiling is generous so a slow-but-progressing boot never trips it; it's
     * disarmed (alarm(0)) the instant the first frame is on screen. */
    #define BOOT_DEADLINE_S 45
    { struct sigaction al; memset(&al,0,sizeof al);
      al.sa_handler = boot_alarm_handler; sigemptyset(&al.sa_mask); al.sa_flags = 0;
      sigaction(SIGALRM,&al,NULL); alarm(BOOT_DEADLINE_S); }
    fprintf(stderr,"=== diskos main start argc=%d ===\n", argc); fflush(stderr);
    /* WiFi bring-up + keep-alive is handled by wifi_supervise() in the main loop (which
     * also restarts the supplicant if it dies, so a known net returning in range auto-
     * joins). Intent is seeded from SYSCONFIG.WIFI_STATUS after cfg_load, below. */
    /* Default the persisted work-mode to 0 (Local) at boot. The stock player's startup jump
     * table (RE 2026-09-05) maps SYSCONFIG.WORK_MODE -> USB gadget: 4=mass-storage EXPORT of the
     * SD, 1=USB-DAC, 0/3/5=Local/no gadget. diskOS previously forced 4 believing it was
     * "LOCALPLAYER", which silently exported the card whenever a cable was attached at boot.
     * Runtime local AUDIO is asserted separately via 0666+0657 (localplayer_workmode_cb), so 0 here does
     * not affect playback. The player launcher independently resets this before stock exec; this
     * is the belt-and-suspenders for hand-deploys. USB-DAC/Storage stay opt-in per session. */
    { char *a[] = { "sh", "-c",
                    "[ -f /usr/data/fiio/db/sysconfig.db ] && sqlite3 -cmd '.timeout 3000' /usr/data/fiio/db/sysconfig.db 'UPDATE SYSCONFIG SET WORK_MODE=0 WHERE ID=1 AND WORK_MODE IS NOT 0'", NULL };
      run_bounded(a, 8000);   /* bounded: a locked/corrupt sysconfig.db can't wedge boot */ }
    /* Confirm the row rather than trusting an UPDATE that may have matched no row.
     * Unconfirmed -> hold this UI's SD activity for the boot. The player launcher
     * performs its own fresh reset/read-back instead of trusting a shared marker. */
    { char *v[] = { "sh", "-c",
                    "[ -f /usr/data/fiio/db/sysconfig.db ] && [ \"$(sqlite3 -cmd '.timeout 3000' /usr/data/fiio/db/sysconfig.db 'SELECT WORK_MODE FROM SYSCONFIG WHERE ID=1')\" = \"0\" ]", NULL };
      if(run_bounded(v, 5000) != 0){ g_sd_hold = 1; fprintf(stderr,"WORK_MODE reset UNCONFIRMED -> diskOS SD activity held this boot\n"); fflush(stderr); } }
    /* SD guard: establish it NOW (before the player is launched 2s after us) so the launcher finds it. If no
     * guard can exist on this system, hold our SD activity: nothing of ours may keep the card busy. */
    if(!rmguard_ensure()){ g_sd_hold = 1; fprintf(stderr,"SD guard could NOT be established -> diskOS SD activity held this boot\n"); fflush(stderr); }
    /* Start the SSH server at boot (if installed) so a wedged USB serial can never
     * strand dev access again: dropbear listens once wlan0 gets an address. Harmless
     * if /usr/data/sshd isn't present; start-ssh.sh no-ops if already running. */
    system("[ -x /usr/data/sshd/start-ssh.sh ] && /usr/data/sshd/start-ssh.sh >/dev/null 2>&1 &");
    (void)fw_os_ver();  /* populate fwcaps' static cache on THIS (main) thread before coldplug_start()
                         * creates the worker - pthread_create is a memory barrier, so the worker reads
                         * the already-initialised cache (no first-init data race between the threads). */
    storage_init();
    /* coldplug_start() now runs from sd_features_gate_cb, after the launcher publishes its verdict */
    { unsigned seed=0; FILE *r=fopen("/dev/urandom","rb"); if(r){ if(fread(&seed,1,sizeof seed,r)!=sizeof seed) seed=(unsigned)time(NULL); fclose(r);} else seed=(unsigned)time(NULL); srand(seed); }  /* seed RNG (shuffle start pos) */
    if(ui_wake_init()) { fprintf(stderr,"UI wake pipe unavailable\n"); return 1; }
    lv_init();
    /* /dev/fb0 may not be ready the instant fiio_init launches us at boot; retry. */
    int fbok=0;
    for(int i=0;i<20;i++){ if(fbpan_create("/dev/fb0")){ fbok=1; break; }
        fprintf(stderr,"fbpan try %d failed, retry\n",i); fflush(stderr); usleep(250000); }
    if(!fbok){ fprintf(stderr,"fbpan failed (gave up)\n"); return 1; }
    cfg_load();
    (void)route_state_restore();  /* restore the live player's route before BT-off/disconnect handlers run */
    fontft_init();
    /* Read the RTC before choosing the palette. Retry on a theme reload if the clock is still unset. */
    if(!getenv("DISKOS_THEME_RELOAD") || time(NULL) < THEME_AUTO_CLOCK_SET){
        char *a[] = { "hwclock", "-s", NULL };
        run_bounded(a, 6000);
    }
    bool needs_theme_card = theme_selection_get().source == THEME_CARD ||
                            cfg_get_str("theme_trial", NULL) != NULL;
    bool theme_read_open = needs_theme_card && theme_boot_read_begin();
    theme_init();
    theme_boot_read_end(theme_read_open);
    swipe_thresh_load();
    int boot_br = read_int_file("/sys/class/backlight/backlight/brightness");   /* the player's value before ours */
    int startup_deferred = powerkey_defer_startup(boot_br);
    settings_apply_startup(!startup_deferred);   /* all settings now; late sleeping fallback keeps brightness 0 */
    if(boot_br == 0 && !startup_deferred && !fw_power_key_driveable())
        (void)ui_backlight_take_foreign(NULL, NULL);   /* discard only the zero our boot restore overwrote */
    wifi_init_intent();         /* seed wifi_on intent from stock WIFI_STATUS (first run only) */
    fprintf(stderr,"step:screens_init\n");fflush(stderr); screens_init();
#ifdef DISKOS_AIRPLAY_PROOF
    ap_proof_init();
#endif
    aps_config sender_cfg = { SYS_DEV_PATHS.sd_root, sender_pause, modes_local_teardown, sender_say, sender_notice,
                              fw_beam_interlock() ? modes_beam_lock : NULL, fw_beam_interlock() ? beam_unlock : NULL };
    aps_sender_init(&g_sender, &g_ho, &sender_cfg);
    if(fw_beam_lock_report() && modes_beam_lock_owed()) ho_owe_unlock(&g_ho, lv_tick_get());   /* V2.73: the last UI died with the beam lock on */
    home_set_settings_click_cb(go_settings);
    library_set_song_click_cb(on_song_play);   /* tap a song -> play it */
    search_set_song_click_cb(on_search_play);   /* search result -> play in all-songs scope (no stale drill ctx) */
    lv_timer_create(hwclock_save_tick, 300000, NULL); /* write system time back to the RTC every 5 min */
    g_t_clock = lv_timer_create(clock_tick, 10000, NULL);   /* refresh wall clock every 10s */
    g_t_book=lv_timer_create(book_tick, 400, NULL);   /* drive the audiobook session: confirm load, resume, checkpoint */
    clock_tick(NULL);                           /* set immediately */
    g_t_status = lv_timer_create(status_poll_cb, 3000, NULL); /* charging/battery/wifi every 3s (BT every ~12s inside); runs at screen-off */
    status_poll_cb(NULL);                        /* populate immediately */
    dnui_init();
    bt_boot_restore();                           /* restore the saved Bluetooth choice */
    g_t_wx  = lv_timer_create(weather_poll, 1000, NULL);  /* apply weather + retry/refresh */
    if(cfg_get_int("weather_on", 1)) weather_fetch_async();   /* first fetch - only with Weather on (Settings off = no network use) */
    g_t_lyr = lv_timer_create(lyrics_poll, 500, NULL);    /* apply finished lyrics fetch */
    lastfm_init();                                        /* load Last.fm config + offline queue */
    lv_timer_create(lastfm_tick, 1000, NULL);            /* watch play-state + drive scrobbles */
    /* Scanner completion is delivered from its durable mailbox. */

    if(!books_ensure_migrated())                         /* move any .m4b left in SONG out to BOOKS (upgrade / no-rescan devices) so books never sit in the music queue */
        lv_timer_create(migrate_books_retry_cb, 3000, NULL);   /* failed (transient reader lock) -> retry off the main loop until it succeeds */
    lv_timer_create(playlist_port_cb, 5000, NULL);       /* bring pre-1.2.0 / stock-migrated playlists into agreement (see playlist_port_cb) */
    lv_timer_create(sd_features_gate_cb, 500, NULL);     /* start SD-backed features only on a positive launcher verdict */
    g_t_art = lv_timer_create(ui_art_poll, 120, NULL); lv_timer_pause(g_t_art);    /* apply finished album-art decode (worker thread) */
    lv_timer_create(localplayer_workmode_cb, 500, NULL);  /* solicit a2 and settle before startup route recovery / V2.40 local init */
    /* Background cover/accent prewarm. The worker self-gates on the user's "Album art
     * caching" setting (off/idle/charging) + a battery-temp throttle, so it's safe to
     * always spawn - it just sleeps while disabled or while the player is warm. */
    /* auto-scan + prewarm now start from sd_features_gate_cb, once the launcher verdict is known */
    /* V2.73 builds a202 with a JSON library (see ipc.c); a later firmware is added only after its format is checked. */
    ipc_set_a2_library(fw_os_ver() == 273);
    ipc_set_dlna_local_guard(fw_os_ver() == 273);   /* V2.73 0100 obeys DLNA mode (ipc.c); other firmware unverified */
    /* Try to connect now; if the player's /ui queue isn't up yet (cold boot),
     * keep retrying in the background so the UI still comes up immediately. */
    if(ipc_start()!=0){
        fprintf(stderr,"ipc not ready, retrying in background\n"); fflush(stderr);
        lv_timer_create(ipc_connect_retry_cb, 1000, NULL);
    }
    /* Startup state-sync: ask the player to re-emit its a2 metadata for the LIVE
     * track so Now Playing is populated on launch (instead of "No Track").
     * 0202 (frame "02020008") is the decoded "request current state" command -
     * verified: player responds with an a202 full-metadata frame.
     * (MEMORY_PLAY was tried before and reverted: that row is the resume
     * BOOKMARK, not the live track, so it showed the wrong song/art/time.)
     * Sent once now (player already running in our launch) plus a one-shot retry
     * to cover the boot case where the player comes up slightly after the UI. */
    ipc_send_probe("02020008");   /* silent: pre-connect miss must not toast "Player didn't respond" */
    /* Retry a few times: at cold boot the player's /player queue appears a few
     * seconds after we start, so a single retry can miss it. */
    lv_timer_t *sync_t = lv_timer_create(state_sync_retry_cb, 2000, NULL);
    lv_timer_set_repeat_count(sync_t, 5);   /* 2,4,6,8,10s then auto-deletes */
    lv_timer_create(ipc_health_cb, 30000, NULL);   /* keep IPC warm + self-heal a player restart */
    /* Custom-still completion and IPC frames notify the owner. */

    /* Touch is default-ON: the whole UI is dead without it, and a fresh install carries no
     * /usr/data/touch_on marker, so opt-in gating meant a stock image booted untouchable.
     * /usr/data/touch_off is the recovery override (e.g. a wedged panel). */
    if(access("/usr/data/touch_off", 0)!=0){
        g_touch = disc_touch_create("/dev/input/event1");
        /* 2nd RAW fd on the same evdev (evdev fans events out to every open fd) - drained each loop
         * purely to detect ANY touch for the screen-off wake, immune to LVGL's tap-coalescing. */
        g_touch_raw = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if(g_touch){
            /* panel mounted 180deg, fb does reverse-copy -> invert both axes (or the stored Screen rotation's inverse) */
            fbpan_bind_touch(g_touch);
            disc_touch_set_filter(g_touch, touch_filter);
            disc_touch_stream(g_touch, touch_report_finished);
            if(g_touch_raw>=0)lv_indev_set_mode(g_touch,LV_INDEV_MODE_EVENT);
            /* cst816t is noisy on a small round panel: require more travel before a
             * press becomes a scroll, so deliberate taps aren't eaten as scrolls
             * (default scroll_limit=10). NB: scroll_throw is a slowdown-%, left at its
             * default - coast feel is a user-testing call, not safe to guess blind. */
            lv_indev_set_scroll_limit(g_touch, TOUCH_SCROLL_LIMIT);
            lv_indev_add_event_cb(g_touch, touch_modal_press_cb,
                                 LV_EVENT_PRESSED, NULL);
            g_dbg = (access("/usr/data/touch_dbg", 0)==0);
            if(g_dbg) dbgdot_init();
            fprintf(stderr,"touch ENABLED indev=%p dbg=%d thresh=%d\n",(void*)g_touch,g_dbg,g_swipe_thresh);
        } else fprintf(stderr,"touch create FAILED\n");
    } else fprintf(stderr,"touch OFF (no /usr/data/touch_on)\n");
    frame_clock_init(lv_display_get_default());
    /* Frame trace: only with the /usr/data/frame_trace flag (as touch_dbg); without it nothing is installed. */
    if(ftrace_init(lv_display_get_default(), g_touch, FTRACE_FLAG, FTRACE_DIR)){
        ftrace_set_content_cb(trace_content_position);
        ftrace_set_mode(0, 0);
    }
    fflush(stderr);

    int start = SCR_HOME;   /* no-arg default = home (boot supervisor launches with no args) */
    if(argc>1){
        if(!strcmp(argv[1],"home"))    start = SCR_HOME;
        else if(!strcmp(argv[1],"library")) start = SCR_LIBRARY;
        else if(!strcmp(argv[1],"nowplaying")) start = SCR_NOWPLAYING;
        else if(!strcmp(argv[1],"settings") || !strncmp(argv[1],"settings:",9)) start = SCR_SETTINGS;
        else if(!strcmp(argv[1],"workmode")) start = SCR_WORKMODE;
        else if(!strcmp(argv[1],"search")) start = SCR_SEARCH;
        else if(!strcmp(argv[1],"quick")) start = SCR_QUICK;
        else if(!strcmp(argv[1],"songinfo")) start = SCR_SONGINFO;
        else if(!strcmp(argv[1],"tune")) start = SCR_TUNE;
        else if(!strcmp(argv[1],"ctx")) start = SCR_NPMENU;
        else if(!strcmp(argv[1],"eq")) start = SCR_EQ;
        else if(!strcmp(argv[1],"apps")) start = SCR_APPS;
        else if(!strcmp(argv[1],"weather")) start = SCR_WEATHER;
        else if(!strcmp(argv[1],"lyrics")) start = SCR_LYRICS;
        else if(!strcmp(argv[1],"saver")) start = SCR_SAVER;
        else if(!strcmp(argv[1],"hub")) start = SCR_NPHUB;
        else if(!strcmp(argv[1],"upnext")) start = SCR_UPNEXT;
        else if(!strcmp(argv[1],"datetime")) start = SCR_DATETIME;
    }
    screen_show(start);
    bool open_theme_list = argc > 1 &&
                           !strcmp(argv[1], "settings:theme_preset");
    if (argc > 1 && !strncmp(argv[1], "settings:", 9) && !open_theme_list)
        settings_open_key(argv[1] + 9);
    /* Paint the splash before a lit launch can block in a deep-link probe. */
    if(!startup_deferred && !getenv("DISKOS_THEME_RELOAD"))
        splash_prepare_visible();
    lv_obj_invalidate(lv_screen_active());
    frame_clock_refresh(true);
    if(argc>1 && !strcmp(argv[1],"wifi")) wifi_open();   /* deep-link: open Wi-Fi + scan */
    if(argc>1 && !strcmp(argv[1],"bt"))   bt_open();     /* deep-link: open Bluetooth + scan */
    if(argc>1 && !strcmp(argv[1],"lyrics")) lyrics_open(); /* deep-link: load + show lyrics */
    capp_bg_adopt(lv_tick_get());
    printf("diskOS up (screen %d)\n", start); fflush(stdout);

    track_state_t st; unsigned last=~0u;
    touch_loop.prev_ts = LV_INDEV_STATE_RELEASED;
    touch_loop.s_press_scr = SCR_HOME;
    screen_backdrag_set_gate(backdrag_gate);
    int last_playing=-1;   /* play/pause inference lives beside the seek dispatch */
    char np_last_path[TRACK_PATH_MAX] = "";   /* last track whose art/backdrop was pushed - so a mere position tick doesn't re-invalidate the 360px backdrop */
    char np_last_title[sizeof st.title] = "", np_last_artist[sizeof st.artist] = "";
    /* screensaver + screen-off timeouts come from the Settings cyclers (index ->
     * seconds via TMAP), re-read each loop so changes apply live. */
    static const int TMAP[5] = {0,30,60,120,300};
    uint32_t last_activity = lv_tick_get();
    int woke = 0;   /* a waking touch is swallowed through its release */
    int bl_state = 0;   /* 0 = normal, 1 = saver-dim, 2 = off */
    uint32_t last_blpoll = 0;   /* PW-10 backlight-rail poll cadence */
    int woken = 0;              /* the player's own level after its wake is still to come */
    /* A late fallback zero stays untouched until the player's wake. Early boot zeros are treated as startup,
     * not sleep: light promptly and follow the next player write without retaining a stale sleep flag. */
    powerkey_t pk = { boot_br, boot_br == 0, 0 };   /* off_seq 0: no diskOS write yet when boot_br was read */
    if(boot_br == 0 && !startup_deferred){
        pk.seen = ui_backlight_written(); pk.player_off = 0;
    }
    if(startup_deferred){ ui_backlight(0); bl_state = 2; g_screen_off = 1; }
    /* V2.57: the player's own screen frames (aa23) drive the state, V2.73 the same; aa03 = it is powering off (0000) or,
     * V2.57 only, entered charge-off mode (0002, see ipc.c) - never inject until the player restarts. The cursors start at 0 like the ipc
     * counters, so frames that arrived during startup are handled on the first pass, not skipped. */
    unsigned scr_seq_seen = 0, aa03_seq_seen = 0, screen_gen_seen = 0, inject_for = 0, inject_gen = 0;
    int poweroff_inhibit = 0, inject_pending = 0; uint32_t inject_due = 0;
    unsigned last_vol_seq = 0, last_volume_key = 0, last_vol_generation = 0;
    /* Start the splash animation clock after blocking startup work so the displayed frame
     * holds through any stall. The top layer covers the startup screen, then reveals it. */
    if(ui_source_switch_pending()) g_sd_deadline = lv_tick_get() + 20000;
    g_t_storage = lv_timer_create(storage_tick, 100, NULL);
    { void system_ota_health_init(void); system_ota_health_init();
      void system_ota_auto_init(void); system_ota_auto_init(); }   /* system.c: proves a trial OTA build healthy after 15 s */
    { void system_ota_rollback_notice(void); system_ota_rollback_notice(); }   /* once after a rollback; the splash reveals it */
    if(getenv("DISKOS_THEME_RELOAD")) unsetenv("DISKOS_THEME_RELOAD");   /* a theme re-launch: no boot splash */
    else splash_start();
    /* Init is complete. Force the final startup refresh (lv_refr_now flushes
     * synchronously on this fb), then disarm the boot watchdog - a painted frame, not
     * merely "lv_timer_handler returned", is what proves we're alive. Log BEFORE
     * disarming (a blocked write must never leave us alive-but-disarmed), and mask
     * SIGALRM across alarm(0) so an already-pending timer can't fire after we disarm. */
    frame_clock_refresh(true);
    if(bl_state == 2) draw_set_dark(1);
    if(g_sd_hold){
        sd_degraded_notice_cb(NULL);
    }
    { static const char okm[] = "=== diskos reached main loop (first frame painted; boot watchdog disarmed) ===\n";
      (void)write(2, okm, sizeof okm - 1);
      sigset_t as; sigemptyset(&as); sigaddset(&as, SIGALRM);
      sigprocmask(SIG_BLOCK, &as, NULL);
      alarm(0);
      signal(SIGALRM, SIG_IGN);
      sigprocmask(SIG_UNBLOCK, &as, NULL); }
    theme_selection_first_frame();
    theme_selection_painted();
    if (open_theme_list) {
        bool list_read_open = theme_boot_read_begin();
        settings_open_key("theme_preset");
        theme_boot_read_end(list_read_open);
        frame_clock_refresh(false);
    }
    playback_set_remote_sink(PB_SRC_AIRPLAY, sender_sink);
    playback_set_cast_sink(cast_sink);   /* Cast transport commands: toggle, next, previous (seek and volume stay unwired) */
    static const char *const watched_files[]={".diskos_launch_status",".diskos_sd_export_intent",".diskos_sd_io_fault",".diskos_sd_io_sender"};
    file_observer_start("/tmp",watched_files,sizeof watched_files/sizeof watched_files[0]);
    unsigned delivery=UI_WAKE_NAMES|UI_WAKE_STILL|UI_WAKE_BT;
    uint32_t still_due=lv_tick_get();
    for(;;){
        delivery=ui_wake_topics(delivery|ui_wake_take());
        if(delivery&UI_WAKE_SCAN){scanner_poll(NULL);delivery&=~UI_WAKE_SCAN;}
        if(delivery&UI_WAKE_NAMES){dnui_deliver();delivery&=~UI_WAKE_NAMES;}
        if((delivery&(UI_WAKE_IPC|UI_WAKE_STILL)) ||
           (custom_still_waiting() && (int32_t)(lv_tick_get()-still_due)>=0)){
            custom_still_tick();still_due=lv_tick_get()+1000;
            delivery&=~UI_WAKE_STILL;
        }
        if(file_observer_take()){
            delivery|=UI_WAKE_ART;
            launch_record_invalidate();
            if(g_t_storage)lv_timer_ready(g_t_storage);
            for(lv_timer_t *t=lv_timer_get_next(NULL);t;t=lv_timer_get_next(t))
                if(t->timer_cb==sd_features_gate_cb)lv_timer_ready(t);
        }
        {void bt_event_deliver(unsigned);bt_event_deliver(delivery);delivery&=~UI_WAKE_BT;}
        if(delivery & UI_WAKE_IPC) ui_refresh_volume_cap();   /* a710 can arrive after the a714 that opened the dial */
        delivery&=~(UI_WAKE_FILES|UI_WAKE_WIFI|UI_WAKE_IPC);
        if(ipc_take_reconnected()) player_reconnected();
        /* The player's power-key frames (aa03) first, before playback recovery, input, the sleep timer and power_tick: a
         * power-off closes the card inside the player's ~3 s warning, and charge-off mode holds idle power-off before
         * any timer of this pass can start a shutdown of its own. */
        power_poll_player_poweroff();   /* value 0000: the player's own power-off */
        int chargeoff_entered = power_chargeoff_poll() == PW_CHG_ENTER;   /* value 0002: charge-off mode and its dialog */
        receiver_entry_tick();
        bt_search_stop_tick();
        bt_search_page_tick();
        wm_tick();
        (void)ipc_fit_edit(playback_source() == PB_SRC_LOCAL ? 0 : -1,
                           g_route_mac[0] != 0, 0);
        if(!g_sd_quiesce && !g_sd_hold) audio_restore_tick();
#ifdef DISKOS_TEST_BT_PREPARE
        bt_prepare_tick();
#endif
        route_resume_tick();
        ipc_bt_autonext_poll(lv_tick_get(),
            fw_os_ver() == 257 && g_route_mac[0] && ui_get_source_mode() == 0 &&
            !ui_receiver_in_use() && !ui_cast_session_active() && !local_start_blocked() &&
            modes_output_route() == OUT_INTERNAL && !cfg_get_int("spdif", 0) &&
            !modes_output_busy() && !ui_player_settling(), cfg_get_int("gapless", -1));
        if(g_settle_armed) (void)ui_player_settling();   /* service the settle expiry every loop so a dormant armed flag can never wrap (~24.9d) into a false "settling" */
        opus_title_tick();
        ipc_get_state(&st);
        wifi_supervise();
        theme_reload_tick();   /* keep wpa_supplicant alive when Wi-Fi should be on (auto-reconnect) */
        /* VOLUME MEMORY: handled NATIVELY by the player, which saves SYSCONFIG.VOLUME on real
         * shutdown and restores it on boot. diskOS does NOT restore/save volume - an earlier
         * attempt to infer it from a714 frames could corrupt cfg under a lossy/backlogged /ui
         * (no ack to correlate our restore's echo). The "boots at 0" seen in dev was our
         * `reboot`s skipping the player's shutdown-save, not a real power-off. VERIFY on device:
         * set a volume, power OFF with the button, power ON -> should return to that volume. */
        /* Observe physical keys before idle expiry. Fall back to reports when
         * no reader is available, preserving older firmware's activity path. */
        int volume_reader_open = sender_keys();
        if(g_volume_keys != last_volume_key){
            last_volume_key = g_volume_keys;
            if(bl_state == 0){
                last_activity = lv_tick_get();
                if(screen_current()==SCR_SAVER) screen_back();
            }
        }
        /* Reports update the visible bar. With a working key reader they
         * never restart either idle countdown. Neither path wakes the panel. */
        /* a player restart forgets the old report (volume_seq 0): count again from the new player's first a714,
         * and never show the forgotten level as a fictitious 0 */
        if(st.player_generation != last_vol_generation){ last_vol_generation = st.player_generation; last_vol_seq = 0; }
        if(st.volume_seq && st.volume_seq != last_vol_seq){
            last_vol_seq = st.volume_seq;
            if(!volume_reader_open){
                power_note_input();
                if(bl_state == 0){
                    last_activity = lv_tick_get();
                    if(screen_current()==SCR_SAVER) screen_back();
                }
            }
            if(bl_state == 0) ui_show_volume(st.volume);
        }
        /* the metadata 'state' field is unreliable (reports 0 while playing); infer play/pause from
         * whether position is advancing. One source of truth in playstate.c (host-tested); matches the
         * original heuristic except a backward/rewind jump no longer counts as advancing. max_adv_ms=0
         * keeps "any forward change counts"; the paused-forward-seek bound is device-tunable. */
        int playing = local_playstate(&st);
        if(playing) ui_note_transport_sent();   /* playback observed this generation (any start, incl. hardware keys): its one-shot is moot */
        g_playing = playing;   /* publish for ui_route_bt/ui_route_analog (raw st.state is unreliable) */
        st.state = playing ? 2 : 1;
        playback_update(&st, ipc_display_title(&st), playing);   /* effective view (slice 15 moves the consumers onto it) */
        ho_note_a607();
        beam_unlock_retry();
        if(!sender_dispatch(&st, playing) && !AP_PROOF_OWNED(&st, playing)) ho_tick(&st, playing);   /* Cast handoff: one early return while nothing is casting; the AirPlay proof build may own the loop instead */
        track_state_t vs; playback_display_state(&vs, &st);   /* 15a: what Now Playing / Home / saver draw (a copy of st while LOCAL) */
#ifdef DISKOS_TEST_OUTPUTS
        if(playback_source() == PB_SRC_LOCAL) modes_usb_hold_view(&vs);
#endif
        if(!ui_receiver_in_use()) ui_record_play(&vs);
        int vplaying = ui_view_playing(), vchg = playback_view_changed();
        /* when the backlight is off (deep idle) nothing is visible - skip the whole
         * UI refresh; it catches up on wake (last/ last_playing stay stale). */
        /* playback-start timeout: retire only after a quiet, bounded wait with no stream. */
        qscope_observe(&st, playback_source() == PB_SRC_LOCAL && ui_get_source_mode() == 0 &&
                            !ui_receiver_in_use() && !ui_cast_session_active(), lv_tick_get());
        if(play_start_failed(&st)){
            if(g_play_pending && lv_tick_elaps(g_play_pending) > 6000){
                g_play_pending = 0;
                play_never_started();
                ui_toast("Couldn't start playback");
                /* No automatic 0666/0657: 0666 releases a live local output. */
            }
        }
        ui_np_title_scroll(bl_state != 2);
        if(bl_state != 2 && (({ int ui_bookmeta_refresh(const track_state_t *); if(g_draw_dark) ui_bookmeta_refresh(NULL); ui_bookmeta_refresh(&vs); }) | (g_draw_dark || st.seq != last || vplaying != last_playing || vchg || ui_take_art_force()))){
            last = st.seq; last_playing = vplaying;
            ui_update(&vs);
            home_set_now_playing(vs.have_track?ipc_display_title(&vs):(vs.path_unavailable?tr("Track unavailable"):NULL),
                                 vs.have_track?vs.artist:(vs.path_unavailable?tr("Path too long"):NULL),
                                 ui_current_accent(), vplaying);
            { void home_set_progress(int, int); int ui_np_progress(void);
              home_set_progress(ui_np_progress(), vs.have_track); }
            { void saver_set_playing(int); saver_set_playing(vplaying); }
            /* The art + backdrop surfaces only change on a TRACK change (or when a decode completes -
             * re-pushed below), NOT on every position tick. Re-setting the 360px backdrop image each
             * second re-invalidated the whole screen and defeated partial rendering. Track identity is
             * "" when nothing is playing (so stopping clears the art). */
            const char *idnow = vs.have_track ? vs.path : "";
            const char *tnow = vs.have_track ? ipc_display_title(&vs) : "", *anow = vs.have_track ? vs.artist : "";
            int art_changed = strcmp(idnow, np_last_path) != 0;
            int song_changed = strcmp(tnow, np_last_title) != 0 || strcmp(anow, np_last_artist) != 0;
            if(art_changed){
                snprintf(np_last_path, sizeof np_last_path, "%s", idnow);
                home_set_art_src(ui_current_thumb_src());
                home_set_backdrop(ui_current_backdrop_src());
            }
            if(art_changed || song_changed){
                snprintf(np_last_title, sizeof np_last_title, "%s", tnow);
                snprintf(np_last_artist, sizeof np_last_artist, "%s", anow);
                saver_set_track(vs.have_track?ipc_display_title(&vs):NULL,
                                vs.have_track?vs.artist:NULL,
                                ui_current_backdrop_src(), vs.have_track?vs.path:NULL);
            }
            quicksettings_refresh(vplaying);
            songinfo_set(&vs);
            npmenu_set(vs.have_track ? &vs : NULL, vplaying, ui_current_thumb_src());
        }
        if(bl_state!=2 && (delivery&(UI_WAKE_ART|UI_WAKE_SHARP))){
            if(delivery&UI_WAKE_ART)ui_art_poll(NULL);
            if(delivery&UI_WAKE_SHARP){void sharp_cover_deliver(void);sharp_cover_deliver();}
            delivery&=~(UI_WAKE_ART|UI_WAKE_SHARP);
        }
        if(bl_state != 2 && g_draw_dark){   /* waking: art that landed while dark, checked against the track set above */
            ui_art_poll(NULL);
            lv_timer_pause(g_t_art);
            clock_tick(NULL);
        }
        /* album art decodes off-thread now, so it usually lands AFTER the seq-gated
         * push above - re-push the art-dependent surfaces when a decode completes.
         * Test bl_state FIRST so the one-shot flag is NOT consumed while the screen is
         * off (bl_state==2): it stays set and is applied on wake, else art goes stale. */
        if(bl_state != 2 && ui_take_art_applied()){
            home_set_art_src(ui_current_thumb_src());
            home_set_backdrop(ui_current_backdrop_src());
            saver_set_track(vs.have_track?ipc_display_title(&vs):NULL,
                            vs.have_track?vs.artist:NULL,
                            ui_current_backdrop_src(), vs.have_track?vs.path:NULL);
            npmenu_set(vs.have_track ? &vs : NULL, vplaying, ui_current_thumb_src());
        }
        /* spin the vinyl only while it's the visible, playing, lit Now Playing */
        ui_vinyl_spin(vplaying && screen_current()==SCR_NOWPLAYING && bl_state==0);
        /* spin while the saver is visible, the screen is on, AND audio is actually
         * playing - a real platter stops when paused. `playing` (position advancing)
         * is the reliable signal; it freezes the vinyl ~1.6s after pause/stop. The saver
         * dims to bl_state==1 the moment it appears, so gate on !=2 (not ==0) for the
         * lit test; a FULLY-off screen (bl_state==2) stops the spin anyway. */
        saver_vinyl_spin(vplaying && screen_current()==SCR_SAVER && bl_state != 2);

        /* surface silent failures (sticky flags persist until the screen is on, so a
         * failure during screen-off is shown on wake rather than lost). */
        if(bl_state != 2){
            /* one toast per tick - toast.c shows only one at a time, so an `if/if`
             * would let the 2nd clobber the 1st. else-if leaves the other flag set
             * to surface on the next tick (both are rare; the 1-tick stagger is unseen). */
            if(cfg_take_save_error())       ui_toast("Couldn't save settings");
            else if(ipc_take_send_error())  ui_toast("Player didn't respond");
        }
#ifdef DISKOS_PROFILE
        struct timespec pa, pb; clock_gettime(CLOCK_MONOTONIC, &pa);
#endif
        mclock_sync(bl_state != 2);
        kit_cursor_sync(bl_state != 2);
        albumwall_poll_sync(bl_state != 2);
        nphub_poll_sync(bl_state != 2);
        if(card_app_tick()) last_activity = lv_tick_get();   /* an open app keeps the screen on; a power press still turns it off */
        int shutdown_input = shutdown_input_blocked();
        touch_loop.shutdown_input = shutdown_input;
        touch_loop.player_off = pk.player_off;
        touch_loop.last_activity = last_activity;
        touch_loop.woke = woke;
        touch_loop.bl_state = bl_state;
        if(shutdown_input) touch_loop.shutdown_touch = 1;
        disc_touch_begin_frame(g_touch);
        back_touch_begin_frame(touch_loop.shutdown_touch || woke || bl_state == 2);
        g_touch_modal_press = 0;   /* set again by touch_modal_press_cb if this frame's reads deliver a press on a dialog */
        if(g_touch && (touch_loop.shutdown_touch || bl_state == 2 || woke)){
            lv_indev_wait_release(g_touch);
            disc_touch_read(g_touch);   /* read the touch now: the latch must see the waking press, not an old sample */
        }
        if(g_touch && !back_touch.blocked && (g_touch_raw >= 0 || screen_backdrag_settling()))
            disc_touch_read(g_touch);
#ifdef DISKOS_TEST_OUTPUTS
        modes_usb_notice();
#endif
        uint32_t wait = lv_timer_handler();
        if(g_touch) disc_touch_finish(g_touch);
        if((touch_loop.shutdown_touch || touch_loop.woke) && !back_touch.down) touch_legacy_dispatch();
        last_activity = back_touch.down && touch_loop.bl_state != 2
                      ? lv_tick_get() : touch_loop.last_activity;
        woke = touch_loop.woke;
        screen_shutdown_released(shutdown_input, screen_gen_seen, scr_seq_seen,
                                 &pk.player_off);
        if(bl_state != 2 && g_draw_dark){   /* waking: repaint everything, then light it (draw_set_dark) */
            /* Artwork completion is retained while dark and applied above. */
            draw_set_dark(0);
            saver_wake();   /* the one deferred Custom-image message, now that the panel is lit */
            ui_np_wake();   /* the sharp cover a dark Now Playing entry did not ask for */
        }
        bl_state = touch_loop.bl_state;
#ifdef DISKOS_PROFILE
        clock_gettime(CLOCK_MONOTONIC, &pb);
        unsigned long long prof_h = (unsigned long long)(pb.tv_sec - pa.tv_sec) * 1000000000ULL + (unsigned long long)(pb.tv_nsec - pa.tv_nsec);
#endif
        /* (boot watchdog was already disarmed before the loop, after the first frame
         * actually painted - see lv_refr_now above.) */

        int alert = power_shutdown_phase() != PW_OFF || shutdown_input_blocked() || power_chargeoff_active() || poweroff_inhibit
                  ? APP_ALERT_NONE : app_alert(pk.player_off, fw_power_key_driveable());
        if(alert == APP_ALERT_PRESS) (void)power_key_inject();
        else if(alert != APP_ALERT_NONE){
            if(bl_state){ wake_backlight(ui_effective_brightness()); bl_state = 0; g_screen_off = 0; }
            if(screen_current() == SCR_SAVER) screen_back();
            last_activity = lv_tick_get();
            if(alert == APP_ALERT_SHOW) app_launch(capp_bg_wants());
        }
        if(g_app_pending == 1){     /* run a launched app between frames */
            g_app_pending = 0;
            touch_loop.edge_back = 0;
            touch_motion_cancel();
            if(card_app_is(g_app_exec)) card_app_open(g_app_exec);   /* closing it shows the Apps screen again */
            else { screen_back(); app_run(g_app_exec); touch_return_from_app(); }
            last = ~0u;             /* force a state refresh after returning */
            last_activity = lv_tick_get();   /* using an app counts as activity */
        }


        /* 0201 is a play/pause TOGGLE, so we must only ever send it while genuinely playing (sending it
         * to a paused player would START playback). Skip briefly after a seek (the play-state read can be
         * transiently wrong), disarm without toggling if already paused, and keep the timer armed if the
         * pause command fails to send. */
        /* a timer whose shutdown was refused or cancelled must still stop the music (#53): it stays armed and pauses */
        if(g_sleep_off == 1 && (power_shutdown_phase() == PW_OFF || power_shutdown_phase() == PW_PROTECTED)){
            g_sleep_off = 2; ui_defer_sleep();   /* the play state may still be stale: a second toggle would start music */
            if(power_shutdown_phase() == PW_PROTECTED && ui_receiver_in_use()) g_sleep_ms = 0;   /* card held: no way back to Local */
        }
        int sleep_guarded = lv_tick_get() < g_sleep_seek_guard;
        /* sleep timer: pause when it elapses */
        int sleep_action = g_sleep_off == 2 ? POWER_SLEEP_PAUSE : cfg_get_int("sleep_action", POWER_SLEEP_PAUSE);
        if(aps_sender_active(&g_sender) && g_sleep_ms && lv_tick_elaps(g_sleep_start) >= g_sleep_ms) aps_sender_cancel_reason(&g_sender, lv_tick_get(), "sleep timer");
        AP_PROOF_SLEEP();
        int cast_slept = cast_sleep_tick(sleep_action);   /* 16a: while casting the receiver is paused instead (the Disc is paused, so the local path would only disarm); it consumes the expiry first */
        /* a receiver holds the source: expiry LEAVES it (never pauses it remotely), so the seek guard and the play state do not apply */
        int sleep_rx = ui_receiver_in_use();
        switch(cast_slept ? PW_SLEEP_WAIT : power_sleep_decide(g_sleep_ms, g_sleep_ms ? lv_tick_elaps(g_sleep_start) : 0, sleep_rx ? 0 : sleep_guarded, sleep_rx ? 1 : playing, sleep_action)){
        case PW_SLEEP_SHUTDOWN:        /* stock "sleep" powers off: close the card, sync, then the player's own power-off */
            if(!g_sleep_off){ g_sleep_off = 1; cfg_set_int("sleep_idx", 0); power_shutdown_request(); }   /* armed until it is off */
            break;
        case PW_SLEEP_DISARM:
            ui_receiver_sleep_expired();
            g_sleep_ms = 0; cfg_set_int("sleep_idx", 0); break;
        case PW_SLEEP_PAUSE:
            ui_receiver_sleep_expired();
            if(sleep_rx){   /* leave the receiver (Local ends up paused); armed until it is gone, then DISARM below */
                receiver_sleep_exit(g_sleep_start);
                break;
            }
            if(sleep_pause_local() == 0){ g_sleep_ms = 0; cfg_set_int("sleep_idx", 0); }  /* paused OK -> disarm */
            /* else: send failed -> keep armed, retry next loop */
            break;
        case PW_SLEEP_WAIT: break;
        }
        /* end-of-chapter sleep: pause once THIS book reaches the target position; disarm if the track
         * changed (the target is a position in a specific book, meaningless against another track). */
        if(g_sleep_eoc >= 0){
            track_state_t sst; ipc_get_state(&sst);
            if(strcmp(sst.path, g_sleep_eoc_path) != 0){
                /* the book rolled over to another track. If the last position we saw on it was near the
                 * target, the chapter/book finished and playback advanced before we caught the exact
                 * target (a last chapter, or a chapterless book, ends at the file end which may never be
                 * reported as a position) -> fulfil the sleep by pausing the track it rolled into. A path
                 * change is an unambiguous completion signal, so it overrides the post-seek guard. If the
                 * last position was NOT near the target, the user navigated away -> just disarm. */
                int completed = (g_sleep_eoc_atend && g_sleep_eoc_lastpos >= 0 && g_sleep_eoc_lastpos >= g_sleep_eoc - 8000);
                if(completed && playing && sleep_pause_local() != 0){
                    /* pause send failed -> keep armed, retry next loop (path still differs) */
                } else {
                    ui_disarm_book_eoc();
                }
            } else {
                g_sleep_eoc_lastpos = sst.position_ms;
                if(sst.position_ms >= g_sleep_eoc && !sleep_guarded){
                    if(!playing){ ui_disarm_book_eoc(); }                          /* already stopped -> disarm */
                    else if(sleep_pause_local() == 0){ ui_disarm_book_eoc(); }  /* paused OK -> disarm */
                    /* else: send failed -> keep armed, retry */
                }
            }
        }

        /* PW-10: power-button presses, seen only as the player's brightness writes - see powerkey_step(). */
        if(fw_power_key_driveable()){
            int on; unsigned sq, pq, gen; ipc_screen_snapshot(&on, &sq, &pq, &gen);
            if(gen != screen_gen_seen){
                screen_gen_seen = gen; scr_seq_seen = aa03_seq_seen = 0;
                poweroff_inhibit = inject_pending = 0; pk.player_off = 0;
            }
            if(pq != aa03_seq_seen){ aa03_seq_seen = pq; poweroff_inhibit = 1; }
            /* A running shutdown owns the panel: a player wake (cable out sends aa23 0001) must not light a dark
             * requested shutdown through wake_backlight (library check while the card closes), nor dark a lit one.
             * The frame is then left unapplied (the cursor means applied): if the shutdown fails, its latest level
             * applies once on release. */
            int panel_owned = shutdown_input_blocked();
            if(panel_owned) inject_pending = 0;
            if(on >= 0 && sq != scr_seq_seen){
                inject_pending = 0;                       /* a newer frame cancels a press not yet sent */
                int step = screen_frame_step(on, bl_state, &pk.player_off, poweroff_inhibit);
                if(!panel_owned){
                    scr_seq_seen = sq;
                    power_note_input();                   /* a press is input: restarts the idle power-off countdown */
                }
                if(!panel_owned) switch(step){
                case SF_INJECT: inject_pending = 1; inject_for = sq; inject_gen = gen; inject_due = lv_tick_get() + 300; break;
                case SF_OFF:      /* the player slept its panel: power the rail down to match */
                    ui_backlight(0); bl_state = 2; g_screen_off = 1;
                    mclock_sync(0);
                    kit_cursor_sync(0);
                    if(screen_current() == SCR_SAVER) screen_back();
                    break;
                case SF_WAKE:     /* the player woke its panel: light it at the user's level */
                    wake_backlight(ui_effective_brightness()); woken = 1; last_blpoll = lv_tick_get();
                    bl_state = 0; g_screen_off = 0; last_activity = lv_tick_get();
                    if(screen_current() == SCR_SAVER) screen_back();
                    break;
                default: break;
                }
            }
            if(inject_pending && (int32_t)(lv_tick_get() - inject_due) >= 0){   /* the player's sleep has finished */
                inject_pending = 0;
                int on2; unsigned sq2, pq2, gen2; ipc_screen_snapshot(&on2, &sq2, &pq2, &gen2);
                if(gen2 == inject_gen && sq2 == inject_for && on2 == 0 && pq2 == aa03_seq_seen && !poweroff_inhibit) (void)power_key_inject();
            }
            /* the player writes its own level ~50 ms after its wake frame: keep the user's (lit or dimmed) */
            if(lv_tick_elaps(last_blpoll) >= 250){
                last_blpoll = lv_tick_get();
                int cbr = read_int_file("/sys/class/backlight/backlight/brightness");
                (void)ui_backlight_take_foreign(NULL, NULL);   /* the frames carry the presses here */
                if(cbr > 0 && cbr != ui_backlight_written() && !pk.player_off
                   && (g_app_pending != APP_OPEN || woken)){   /* later, an open app sets its own */
                    if(bl_state == 0) ui_backlight(ui_effective_brightness());
                    else if(bl_state == 1) ui_backlight(dim_level());
                }
                woken = 0;
            }
        } else if(lv_tick_elaps(last_blpoll) >= 250){
            last_blpoll = lv_tick_get();
            /* a press our own write overwrote since the last poll first (a tap or the dim timer in the same 250 ms),
             * then the live value */
            for(int pass = 0; pass < 2; pass++){
                int was_dark = bl_state == 2; unsigned at_seq = ui_backlight_write_seq();
                int cbr = pass == 0 ? ui_backlight_take_foreign(&was_dark, &at_seq) : read_int_file("/sys/class/backlight/backlight/brightness");
                if(cbr < 0) continue;
                if(pk.seen < 0){ pk.seen = cbr; pk.player_off = (cbr == 0); pk.off_seq = ui_backlight_write_seq(); continue; }
                int act = powerkey_step(&pk, cbr, pass == 0 ? -1 : ui_backlight_written(), at_seq, was_dark);
                if(act != PK_NONE) power_note_input();   /* a press is input: restarts the idle power-off countdown */
                switch(act){
                case PK_OFF:      /* the player put the panel to sleep: power the rail down to match */
                    ui_volume_cancel_touch(g_touch);
                    ui_backlight(0); bl_state = 2; g_screen_off = 1;
                    mclock_sync(0);
                    kit_cursor_sync(0);
                    if(screen_current() == SCR_SAVER) screen_back();
                    break;
                case PK_WAKE:     /* the player woke the panel: light it at the user's level (Outdoor: full), not the player's */
                    wake_backlight(ui_effective_brightness());
                    bl_state = 0; g_screen_off = 0; last_activity = lv_tick_get();
                    if(screen_current() == SCR_SAVER) screen_back();
                    break;
                case PK_RELEVEL:  /* the player rewrote a level on a showing screen: keep diskOS's (lit or dimmed) */
                    if(bl_state == 0) ui_backlight(ui_effective_brightness());
                    else if(bl_state == 1) ui_backlight(dim_level());
                    break;
                default: break;
                }
            }
        }

        /* screensaver + backlight power saving:
         * idle > saver_timeout       -> show saver, dim backlight
         * idle > saver+screenoff      -> backlight off entirely
         * saver disabled: Screen Off is counted directly from last activity. */
        int si = cfg_get_int("saver_idx", 2), oi = cfg_get_int("screenoff_idx", 3);
        int saver_timeout   = (si>=0 && si<5) ? TMAP[si] : 60;
        int screenoff_extra = (oi>=0 && oi<5) ? TMAP[oi] : 120;
        /* Never sleep while the on-screen keyboard is open: it owns all touch, so a
         * dimmed/off saver couldn't be woken mid-typing (e.g. entering a Wi-Fi password). */
        /* Screen-off/dim wake on RAW touch: drain the raw evdev fd; ANY event means a finger touched,
         * so we wake even when LVGL coalesced the whole tap into a no-press-edge RELEASED (the reason
         * a dark panel needed many taps to wake). Drained every loop (even awake) so it never backs
         * up; only acts when the panel is dimmed/off (bl_state != 0). */
        bool any = touch_raw_drain();
        if(any && bl_state && !pk.player_off && !shutdown_input_blocked()){
            last_activity = lv_tick_get();
            if(bl_state == 2 || screen_current() == SCR_SAVER){ woke = 1; if(g_touch) lv_indev_wait_release(g_touch); }
            wake_backlight(ui_effective_brightness()); bl_state = 0; g_screen_off = 0;
            if(screen_current() == SCR_SAVER) screen_back();
        }
        int shutdown_before_power_tick = shutdown_input_blocked();
        if(appstores_awake() && !power_chargeoff_active()) last_activity = lv_tick_get();
        if(kbinput_active() && !power_chargeoff_active()) last_activity = lv_tick_get();   /* a keyboard hidden under the charge-off dialog keeps nothing awake */
        power_tick(last_activity, playing);   /* AFTER all input is consumed (a pending touch must win the race): SD-safe shutdown, diskOS idle power-off, temperature notice */
        power_battery_tick();   /* live empty countdown also runs while the panel is dark */
        {
            /* Light the panel for the player's power-key screens (after the aa23 frames above):
             * - the player's own power-off (power key, cable out in charge-off mode) on a dark panel, for the closing
             *   animation, as stock shows its power-off screen lit;
             * - entering charge-off mode, for the dialog: the player wakes only a screen IT turned off (it sends aa23 0001
             *   then, handled above), so a panel diskOS darkened itself stays dark unless lit here. A newer player-owned
             *   screen-off (pk.player_off) and a requested shutdown already running keep theirs.
             * Not wake_backlight: no library check while the card closes. The repaint and the light follow at the top of
             * the next pass (draw_set_dark). */
            int shutdown_wake = power_take_shutdown_wake();
            int chargeoff_wake = chargeoff_entered && !pk.player_off && power_shutdown_phase() == PW_OFF;
            if(chargeoff_wake || (shutdown_wake && bl_state == 2)){
                if(screen_current() == SCR_SAVER) screen_back();
                g_manual_sleep = 0;   /* a Sleep tile countdown must not dark it again */
                last_activity = lv_tick_get();
                bl_state = 0; g_screen_off = 0; pk.player_off = 0;
                ui_backlight(ui_effective_brightness());
            }
        }
        int in_saver = (screen_current()==SCR_SAVER);
        /* a manual Sleep request ends the moment the panel is woken (we leave SCR_SAVER) */
        if(g_manual_sleep && !in_saver) g_manual_sleep = 0;
        int manual = g_manual_sleep;
        /* Art-based savers (cover=0, vinyl=4) are a NOW-PLAYING display - only show them while
         * something is playing; with nothing playing they're pointless (and were showing when
         * they shouldn't). Time/info savers (analog=1, minim=2, weather=3) stay useful idle.
         * A suppressed art saver still power-saves the backlight below. */
        int sstyle    = cfg_get_int("saver_style", 0);
        int art_saver = (sstyle == 0 || sstyle == 4);
        int saver_ok  = (!art_saver || playing);
        if(shutdown_anim_active()){
            /* the closing animation keeps the panel at its current level (stock's power-off screen stays lit) */
        } else if(saver_timeout > 0 || manual){
            /* manual sleep runs its dim/off countdown from the tile tap, independent of the
             * (possibly disabled) auto-saver timer */
            uint32_t idle = manual ? lv_tick_elaps(g_manual_sleep_at) : lv_tick_elaps(last_activity);
            int past_dim = (saver_timeout > 0 && idle > (uint32_t)saver_timeout*1000);
            /* auto-enter only in timeout mode AND only when the saver is appropriate now (art
             * savers need playback). The Sleep tile already opened SCR_SAVER (manual).
             * Gate on bl_state==0: enter ONLY from the fully-lit state. Once dimmed (1) or off (2)
             * we never (re-)enter - after full-off we deliberately LEAVE the saver (below), and
             * re-entering each loop would churn screen_show and revive saver animation behind a
             * dark panel. */
            if(past_dim && !in_saver && bl_state==0 &&
               !screen_modal_open() && (saver_ok || manual)){
                screen_show(SCR_SAVER); in_saver = 1;
            }
            /* dim once idle past the timeout (manual: immediately) - whether or not a saver
             * screen is up, so a suppressed art saver still sleeps the screen normally. */
            if((in_saver || past_dim || manual) && bl_state==0){
                /* the vinyl art-showcase saver stays at the user's brightness; everything else
                 * (incl. a suppressed art saver just dimming the current screen) crushes to a
                 * low dim. bl_state still -> 1 so the screen-off timer powers the panel down. */
                ui_backlight(dim_level()); bl_state = 1;
            }
            /* full off after the screen-off delay. Manual sleep uses the configured Screen Off
             * delay when set, else a 10s default so the tile actually powers the panel down. */
            uint32_t off_at = manual ? (uint32_t)(screenoff_extra > 0 ? screenoff_extra : 10)*1000
                                     : (uint32_t)(saver_timeout+screenoff_extra)*1000;
            if(bl_state==1 && (manual || screenoff_extra > 0) && idle > off_at){
                ui_backlight(0); bl_state = 2; g_screen_off = 1;
                mclock_sync(0);
                kit_cursor_sync(0);
                /* screen fully off -> STOP the screensaver. Leaving SCR_SAVER: (a) satisfies "the
                 * saver stops when the screen turns off"; (b) pops back to the screen shown BEFORE
                 * the saver, so a later wake lands there, not on the saver; (c) makes saver_anim_cb
                 * a no-op (it self-gates on screen_current()==SCR_SAVER) so the analog seconds hand
                 * stops. SAVER transitions are instant (no slide) - one cheap repaint behind a dark
                 * panel. Guard on ==SCR_SAVER: a merely-dimmed non-saver screen has nothing to pop. */
                if(screen_current()==SCR_SAVER) screen_back();
            }
        } else if(screenoff_extra > 0 && bl_state==0 &&
                  lv_tick_elaps(last_activity) > (uint32_t)screenoff_extra*1000){
            /* No saver means no dim stage: honour the one selected deadline,
             * without adding a second delay or opening a screen just to close it. */
            ui_backlight(0); bl_state = 2; g_screen_off = 1;
            mclock_sync(0);
            kit_cursor_sync(0);
            if(screen_current()==SCR_SAVER) screen_back();
        }

        /* Pause view work while dark, then wait for descriptor readiness or the
         * earliest active controller/LVGL deadline. Input interrupts the wait. */
        mclock_sync(bl_state != 2);
        kit_cursor_sync(bl_state != 2);
        polls_set_paused(bl_state == 2);
        if(bl_state == 2) draw_set_dark(1);
        albumwall_poll_sync(bl_state != 2);
        g_screen_off = (bl_state == 2);   /* publish for the slow polls (skip the hcitool spawn while off) */
        if(shutdown_anim_active()) shutdown_anim_update(power_shutdown_phase(), !g_screen_off);   /* observe after every panel transition */
        screen_shutdown_released(shutdown_before_power_tick, screen_gen_seen,
                                 scr_seq_seen, &pk.player_off);
        { void system_ota_auto_poll(void); system_ota_auto_poll(); }
        advance_probe_tick(bl_state != 2);
        g_bl_idle = (bl_state >= 1);   /* prewarm worker reads this: only work while dimmed/off */
#ifdef DISKOS_PROFILE
        int busy = lv_anim_count_running() > 0 || touch_loop.prev_ts == LV_INDEV_STATE_PRESSED;
#endif
        power_close_show_pending();
        uint64_t wait_origin=ui_wake_now();
        uint32_t now=lv_tick_get();
        wait=ui_deadline_min(UINT32_MAX,now,power_next_deadline());
        if(g_wm.active)wait=ui_deadline_min(wait,now,g_wm.deadline);
        if(power_close_polling()) wait=ui_deadline_min(wait,now,now+100);
        /* Legacy brightness is an independent physical input with no verified
         * universal event path. Preserve its 250-ms observation deadline. */
        wait=ui_deadline_min(wait,now,last_blpoll+250);
        if(g_draw_dark && bl_state!=2)wait=0; /* wake repaint precedes brightness without another sleep */
        if(touch_loop.prev_ts==LV_INDEV_STATE_PRESSED)wait=ui_deadline_min(wait,now,now+33);
        if(inject_pending)wait=ui_deadline_min(wait,now,inject_due);
        if(g_sleep_ms){
            uint32_t due=g_sleep_start+g_sleep_ms;
            if((int32_t)(now-due)>=0)due=now+100; /* failed pause/send retry */
            wait=ui_deadline_min(wait,now,due);
        }
        if(g_sleep_eoc>=0)wait=ui_deadline_min(wait,now,now+250);
        if(g_route_resume.pending){
            wait=ui_deadline_min(wait,now,g_route_resume.deadline);
            if(g_route_resume.started && !g_route_resume.sent){
                uint32_t due=modes_output_busy() || !ui_local_playback_allowed() || ui_player_settling() ? now+100 : g_route_resume.probe_at;
                wait=ui_deadline_min(wait,now,due);
            }
        }
        if(g_audio_pending){
            uint32_t due=g_audio_retry_set ? g_audio_retry_at+5000 : g_audio_probe_set ? g_audio_probe_at+1000 : now+100;
            wait=ui_deadline_min(wait,now,due);
        }
        if(g_settle_armed && g_settle_started && (int32_t)(g_settle_until-now)>0)wait=ui_deadline_min(wait,now,g_settle_until);
        if(g_play_pending)wait=ui_deadline_min(wait,now,now+250); /* PCM/terminal-sample evidence */
        /* Local transport inference now holds a playing seek until its report
         * or timeout. Preserve those expiries without waiting for another IPC frame. */
        if(g_ps_seek.active){
            wait=ui_deadline_min(wait,now,g_ps_seek.sent_tick+4000);
            if(g_ps_seek.landed)wait=ui_deadline_min(wait,now,g_ps_seek.landing_tick+2500);
        }else if(playing && st.position_ms>0){
            wait=ui_deadline_min(wait,now,g_ps.change_tick+1600);
        }
        if(g_rxsw.active || g_sender_pending ||
           (aps_sender_active(&g_sender) && g_sender.phase!=APSS_RUNNING) ||
           (ho_get(&g_ho)!=HO_LOCAL && ho_get(&g_ho)!=HO_CASTING) ||
           g_pickreq.pend || g_sender_return.pending || g_cast_return.pending)
            wait=ui_deadline_min(wait,now,now+30); /* active source-controller transitions */
        else if(aps_sender_active(&g_sender) || ho_get(&g_ho)==HO_CASTING)
            /* Existing source snapshots lack a pollable completion descriptor.
             * Preserve their lit/dark observation latency; do not animate at 33 Hz in a pocket. */
            wait=ui_deadline_min(wait,now,now+(bl_state==2 ? 200 : 30));
        if(shutdown_input_blocked())wait=ui_deadline_min(wait,now,now+100);
        if(custom_still_waiting())wait=ui_deadline_min(wait,now,still_due);
        if(g_theme_reload.pending)wait=ui_deadline_min(wait,now,g_theme_reload.deadline);
        /* Saver/screen-off expiry is also checked after input, before sleeping. */
        if(bl_state!=2){
            uint32_t at=manual ? g_manual_sleep_at : last_activity;
            uint32_t seconds=bl_state==1 ? (manual ? (screenoff_extra>0 ? screenoff_extra : 10) : saver_timeout+screenoff_extra)
                                            : saver_timeout>0 ? saver_timeout : screenoff_extra;
            if(seconds && (int32_t)(now-(at+seconds*1000+1))<0)
                wait=ui_deadline_min(wait,now,at+seconds*1000+1);
        }
        if(g_t_storage){
            int active=g_sd_phase==SD_DRAIN || g_sd_phase==SD_WAIT_HOST || g_sd_phase==SD_WAIT_LOCAL ||
                (g_sd_phase==SD_LOCAL && !sd_io_allowed());
            if(active)lv_timer_resume(g_t_storage);else lv_timer_pause(g_t_storage);
            if(active)wait=ui_deadline_min(wait,now,now+100);
        }
        {void saver_poll_sync(int);saver_poll_sync(bl_state!=2);}
        {void ui_receiver_poll_sync(void);ui_receiver_poll_sync();}
        {void upnext_fill_sync(int);upnext_fill_sync(bl_state!=2);}
        {void folderbrowser_poll_sync(int);folderbrowser_poll_sync(bl_state!=2);}
        if(g_t_book){
            /* A playing orphaned book still needs adoption after UI restart;
             * ordinary music has no audiobook checkpoint work. */
            if(book_session_active() || (playing && mdb_is_book_path(st.path)))lv_timer_resume(g_t_book);
            else lv_timer_pause(g_t_book);
        }
#ifdef DISKOS_PROFILE
        { struct timespec pc; clock_gettime(CLOCK_MONOTONIC, &pc);
          unsigned long long body = (unsigned long long)(pc.tv_sec - pa.tv_sec) * 1000000000ULL + (unsigned long long)(pc.tv_nsec - pa.tv_nsec) - prof_h;
          prof_loop(busy, bl_state, lv_anim_count_running(), prof_h, body); }
#endif
        if((touch_scroll_target() || back_touch.owner != BACK_TOUCH_NONE ||
            albumwall_motion_running() || screen_backdrag_settling()) && !touch_view_live())
            touch_motion_cancel();
        if(bl_state != 2){
            bool motion = screen_page_moving() || screen_backdrag_settling() ||
                          touch_scroll_running() || albumwall_motion_running();
            if(motion || frame_clock_deadline() != UINT64_MAX)
                frame_clock_run(frame_clock_now(), motion, touch_motion_frame);
        }
        for(lv_timer_t *timer=lv_timer_get_next(NULL);timer;timer=lv_timer_get_next(timer)){
            if(!timer->paused && !frame_clock_excludes(timer))wait=ui_deadline_min(wait,now,timer->last_run+timer->period);
        }
        if(capp_active() || capp_bg_ending())wait=ui_deadline_min(wait,now,now+100);
        else if(capp_bg_count())wait=ui_deadline_min(wait,now,now+1000);
        int inputs[]={g_touch_raw,g_key_fd,file_observer_fd(),disc_touch_deferred_fd(g_touch),capp_key_fd(),storelink_fd(),
                      capp_bg_fd(0),capp_bg_fd(1),capp_bg_fd(2)};
        _Static_assert(CAPP_BG_MAX == 3, "one entry for each");
        uint64_t deadline = frame_clock_deadline();
        if(wait_origin + wait < deadline) deadline = wait_origin + wait;
        ui_wake_wait(deadline,inputs,sizeof inputs/sizeof inputs[0]);
    }
    return 0;
}
