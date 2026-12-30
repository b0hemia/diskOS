/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#include "screens.h"
#include "theme.h"
#include "theme_kit.h"
#include "modes.h"
#include "receiver.h"
#include "cast_handoff.h"
#include "config.h"
#include "i18n.h"
#include "fwcaps.h"
#include <stdint.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <glob.h>

/* Audio Source picker (stock: Working mode) - mirrors stock's "Working mode" list. Tapping a mode replays
 * the captured V2.28 switch sequence via ui_set_source_mode() and marks it selected.
 * 0=Local 1=USB-DAC 2=BT-Receiving 3=USB-Storage. USB Audio (stock's "USB AUDIO"), is an OUTPUT
 * route of the Local source (the Disc feeds an external USB DAC), not a source mode: see the output section. */

typedef struct { int action; const char *name, *sub; } modeinfo_t;
static const modeinfo_t MODES[] = {
    { 0, "Local Playback",      "Play from the microSD card" },
    { 2, "Bluetooth Receiving", "Play audio sent from a phone" },
    { SOURCE_AIRPLAY, "AirPlay Receiving", "Play audio sent from an iPhone or Mac" },
    { 1, "USB DAC",             "Be a USB sound card for a PC" },
    { 3, "USB Storage",         "Open the card on a computer" },
#ifdef DISKOS_TEST_OUTPUTS
    { SOURCE_USB_AUDIO, "USB Audio",           "Play through an external USB DAC" },   /* device-unverified: test builds only */
#endif
};
#define N_MODES ((int)(sizeof(MODES)/sizeof(MODES[0])))
static int mode_row(int action){
    for(int i=0;i<N_MODES;i++) if(MODES[i].action == action) return i;
    return -1;
}

static lv_obj_t *g_check[N_MODES];   /* per-row checkmark label */
static lv_obj_t *g_row[N_MODES];     /* per-row button (for the selected highlight) */
static bool g_rows_fitted;

/* OUTPUT-ROUTE-BEGIN */
/* Output route: Internal DAC / SPDIF / USB Audio (SPDIF row + USB Audio picker row: -DDISKOS_TEST_OUTPUTS builds only).
 * Stock V2.57 (mq_ui_257.dis):
 *   Settings SPDIF toggle (0x480510 -> 0x464f0c):  0666 <6|4>, 0657 8                       (no 0642, no sleep)
 *   Working Mode callback 0x46bbac (200 ms one-shot): internal/SPDIF (0x46bd28): 0666 <6|4>, usleep 100 ms (0x186a0), 0642 0, 0657 8
 *                                                    USB AUDIO (0x46bd90):       0666 3, 0642 5, 0657 8
 * 0666 payloads are the player's out modes (mq_player_257 set_out_device 0x47bf24): 6 local analog, 4 SPDIF_TX, 3
 * USB_HOST. The player's 0666 handler (0x4f1294) closes the player and re-inits the output; 0657 8 then sets
 * LOCALPLAYER again, so a 0666 not followed by 0657 8 leaves NO_WORK_MODE (dead player). Stock sends no pause;
 * diskOS does (0666 into a live stream killed mq_player): a switch is pause ->
 * PCM proven quiet for OUT_QUIET_MS -> route -> work mode -> resume. Leaving USB audio always uses the full sequence
 * (0642 0 drops the host request).
 * USB host (mq_player_257): the 0642 handler (pointer 0x83a640 -> 0x4f1474) stores the mode byte the USB-mode thread
 * 0x4e5af8 reads (0x4e5b9c); mode 5 switches the OTG role to host, calls set_out_device(3) and only then turns the
 * SGM41513 OTG boost (VBUS) on (0x4e332c). So the DAC is powered and enumerates only AFTER 0642 5: its card cannot be a
 * precondition. set_out_device(3) without /proc/asound/card1 picks the silent USB_HOST_NULL sink (7, 0x47c040), and a
 * failed card parse keeps the old sink (0x47c058 -> 0x47c0a4); on_usb_audio_add (0x4f39c4) retries 3 when a card
 * appears and on_usb_audio_remove (0x4f38e0) moves 3 -> 7 on unplug. diskOS watches host role and USB playback
 * enumeration, pauses across a brief unplug, and leaves Play to the user. Recovery retries the full internal
 * sequence on a live player connection and verifies device role before confirming the change. */
#ifndef OUT_PCM_GLOB
#define OUT_PCM_GLOB "/proc/asound/card*/pcm*p/sub*/status"
#endif
#ifndef OUT_USB_ROLE
#define OUT_USB_ROLE "/sys/class/usb_role/13500000.otg_new-role-switch/role"
#endif
#ifndef OUT_USB_CARD
#define OUT_USB_CARD "/proc/asound/card1"
#endif
#ifndef OUT_USB_CARD_LIST
#define OUT_USB_CARD_LIST "/proc/asound/cards"
#endif
#ifndef OUT_DAC_WAIT_MS
#define OUT_DAC_WAIT_MS 8000   /* after 0642 5: stock's thread sleeps 1 s, then role + VBUS, then the DAC enumerates (device timing UNVERIFIED) */
#endif
#define OUT_QUIET_MS HO_QUIET_MS
#define OUT_WAIT_MS  3000
#define OUT_WORKMODE "0657000C0008"
#define OUT_PAUSE    "0201000C0000"
typedef struct { const char *route, *gadget; unsigned settle_us; } out_seq_t;
static const out_seq_t OUT_SEQ[3] = {
    { "0666000C0006", "0642000C0000", 100000 },  /* OUT_INTERNAL */
    { "0666000C0004", "0642000C0000", 100000 },  /* OUT_SPDIF */
    { "0666000C0003", "0642000C0005", 0 },       /* OUT_USB */
};
static void modes_ui_refresh(void);
static int g_out_route = OUT_INTERNAL;
static unsigned g_out_gen = 0;
static unsigned g_spdif_chosen = 0xFFFFFFFFu;   /* the player generation in which a switch made here selected SPDIF */
static struct { int target, was_playing, full, from, key_pending, key_probed; unsigned gen, key_report; uint32_t key_tick; uint64_t playback_token; char path[TRACK_PATH_MAX]; long pos; uint32_t t0, quiet0; ho_drain drain; lv_timer_t *tm; } g_osw;
static int g_rec = 0; static unsigned g_rec_gen = 0; static uint32_t g_rec_quiet0; static ho_drain g_rec_drain; static lv_timer_t *g_rec_tm = NULL;

static void out_set_state(int r){
    g_out_route = r; g_out_gen = ipc_generation();
    if(cfg_get_int("spdif", 0) != (r == OUT_SPDIF)) cfg_set_int("spdif", r == OUT_SPDIF);   /* the Settings toggle mirrors the real route, never a wish */
}
int modes_output_route(void){
#ifdef DISKOS_TEST_OUTPUTS
    if(g_out_route == OUT_SPDIF && g_out_gen != ipc_generation()) out_set_state(OUT_INTERNAL);
#else
    if(g_out_route != OUT_INTERNAL && g_out_gen != ipc_generation()) out_set_state(OUT_INTERNAL);
#endif
    return g_out_route;
}
static struct { int target, via_mode; uint32_t t0; lv_timer_t *tm; } g_cp;   /* 16b: an output selection waiting for Cast to end */
#ifdef DISKOS_TEST_OUTPUTS
enum { DAC_ENUMERATE, DAC_READY, DAC_MISSING, DAC_RESET, DAC_VERIFY };
static struct {
    int phase, lost, locked, pause_sent, resume_local, next_source, final_route;
    int role_wait, host_seen;
    unsigned gen, notice, transport, pause_report;
    uint32_t t0, quiet0, role_at, pause_at, probe_at;
    ho_drain drain;
    lv_timer_t *tm;
    const char *result;
    char card[128];
    track_state_t saved;
    int restore_position;
} g_dw;
/* Host role does not prove the worker consumed selector 5. An early 0 can
 * be lost, leaving boost on and the debug link down until reboot. This
 * race is accepted for V2.57 DAC testing in DISKOS_TEST_OUTPUTS builds. */
static int out_usb_capable(void){ return fw_os_ver() == 257 && fw_beam_interlock(); }
static int dw_busy(void){
    return g_dw.tm && (g_dw.gen != ipc_generation() ||
        (g_dw.phase != DAC_READY && g_dw.phase != DAC_MISSING));
}
#endif
void modes_output_reset(void){
#ifdef DISKOS_TEST_OUTPUTS
    if(g_dw.tm) return;   /* the USB watcher must verify its reset across reconnect */
#endif
    out_set_state(OUT_INTERNAL);
}
void modes_output_observe(int spdif, unsigned gen){
#ifdef DISKOS_TEST_OUTPUTS
    if(g_dw.tm) return;
#endif
    if(g_out_route == OUT_USB) return;   /* the USB DAC route is not reported by a824 */
    if(gen != ipc_generation()) return;
    g_out_route = spdif ? OUT_SPDIF : OUT_INTERNAL;
    g_out_gen = gen;
    if(cfg_get_int("spdif", 0) != spdif) cfg_set_int("spdif", spdif);
    (void)modes_output_route();   /* invalidate if reattached during the settings write */
}
/* 1 = SPDIF was selected here in this player; 0 also when the route is only known from a report (stock's saved choice) */
int modes_output_spdif_chosen(void){ return modes_output_route() == OUT_SPDIF && g_spdif_chosen == ipc_generation(); }
int modes_output_busy(void){
#ifdef DISKOS_TEST_OUTPUTS
    if(dw_busy()) return 1;
#endif
    return g_osw.tm != NULL || g_rec || g_cp.tm != NULL;
}
static int out_send(const char *f, int automatic, unsigned gen){
    return automatic ? ipc_send_automatic(f, gen) : ipc_send_cmd(f);
}
/* The active USB route is owned by the switch/watch timer. */
int modes_local_init(int with_gadget){
    unsigned gen = ipc_generation();
    if(with_gadget && ui_player_settling()) return -1;
    int r = modes_output_route();
#ifdef DISKOS_TEST_OUTPUTS
    if(dw_busy()) return -1;
    if(r == OUT_USB) return g_dw.phase == DAC_READY ? 0 : -1;
#endif
    if(r != OUT_USB && with_gadget && out_send(OUT_SEQ[r].gadget, with_gadget, gen) != 0) return -1;
    int rc = out_send(OUT_SEQ[r].route, with_gadget, gen) != 0 ? -1 : 0;
    if(rc != 0 && with_gadget) return -1;   /* the boot timer retries the whole init next tick */
    /* the play preamble (with_gadget 0) is best effort like the old inline pair: 0657 8 is attempted whatever 0666 returned */
#ifndef DISKOS_TEST_OUTPUTS
    if(r == OUT_USB && out_send(OUT_SEQ[r].gadget, with_gadget, gen) != 0) rc = -1;
#endif
    if(out_send(OUT_WORKMODE, with_gadget, gen) != 0) rc = -1;
    return rc;
}
/* 1 only when every playback PCM node is readable and none is RUNNING or DRAINING; unreadable / no nodes = not proven */
static int out_pcm_probe(int require_closed){
    glob_t g; int quiet = 1;
    if(glob(OUT_PCM_GLOB, 0, NULL, &g) != 0) return 0;
    for(size_t i = 0; i < g.gl_pathc && quiet; i++){
        FILE *f = fopen(g.gl_pathv[i], "r"); char l[96] = "";
        if(!f){ quiet = 0; break; }
        if(!fgets(l, sizeof l, f)) l[0] = 0;
        fclose(f);
        if(!l[0] || strstr(l, "RUNNING") || strstr(l, "DRAINING")) quiet = 0;
        if(require_closed && strcmp(l, "closed\n") != 0 && strcmp(l, "closed") != 0) quiet = 0;
    }
    globfree(&g);
    return quiet;
}
static int out_pcm_quiet(void){ return out_pcm_probe(0); }
int modes_receiver_quiet(void){ return out_pcm_probe(1); }
int modes_local_teardown(unsigned generation){ return ipc_send_automatic("0657000C0008", generation); }
#ifndef BEAM_LOCK_MARK
#define BEAM_LOCK_MARK "/tmp/.diskos_beam_lock"
#endif
/* 1 = created now, 0 = already there (an older unlock is still owed), -1 = no marker */
static int beam_mark_set(void){
    int fd = open(BEAM_LOCK_MARK, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if(fd >= 0){ close(fd); return 1; }
    return modes_beam_lock_owed() ? 0 : -1;
}
/* Beam interlock (not the receiver path: modes_local_teardown stays the one shared Local reselect). V2.57: with the player
 * paused 0657000C0002 closes every playback PCM and the stock key 250 then does nothing (device-verified 2026-11-11). */
int modes_beam_lock(unsigned generation){
    if(fw_os_ver() == 273 && ui_source_switch_pending()) return IPC_SEND_DEFERRED;   /* V2.73: 0657 defers behind a running 06d5; the lock waits for its ack (the machine's window bounds it) */
    int made = 0;
    if(fw_beam_lock_report() && (made = beam_mark_set()) < 0) return -1;   /* marker first: dying after the send must not lose the unlock */
    int rc = ipc_send_automatic("0657000C0002", generation);
    if(rc != 0 && made) modes_beam_lock_forget();
    return rc;
}
int modes_beam_unlock(void){
    int rc = ipc_send_automatic("0657000C0008", ipc_generation());
    if(rc == 0 && fw_beam_lock_report()) modes_beam_lock_forget();
    return rc;
}
/* V2.73: a UI that dies with the lock on leaves the player in NO_WORK_MODE (its play key and button are dead). tmpfs marker, gone
 * after a reboot: set before the lock is queued, removed when the unlock is queued; the next start owes the unlock (main.c). */
int modes_beam_lock_owed(void){
    int fd = open(BEAM_LOCK_MARK, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if(fd < 0) return 0;
    close(fd); return 1;
}
void modes_beam_lock_forget(void){ (void)unlink(BEAM_LOCK_MARK); }
/* 0 = whole sequence sent; -1 = the 0666 was refused (nothing changed); -2 = the route moved but the tail failed */
/* User sends (a failure is the user's "Player didn't respond", pinned in test_startup_readiness), each one only while the
 * player is still the switch's generation: a reconnect inside the settle sleep gets none of the tail. */
static int out_seq_frame(const char *f){
    return ipc_send_cmd_for_generation(f, g_osw.gen);
}
static int out_seq_send(int t, int full){
#ifdef DISKOS_TEST_OUTPUTS
    if(t == OUT_USB){
        unsigned gen;
        if(!out_usb_capable() || ui_usb_gadget_bound() != 0 ||
           !ipc_confirmed_snapshot(&gen) || gen != g_osw.gen) return -1;
    }
#endif
    if(out_seq_frame(OUT_SEQ[t].route) != 0) return -1;
    if(full){
        if(OUT_SEQ[t].settle_us) usleep(OUT_SEQ[t].settle_us);
        if(out_seq_frame(OUT_SEQ[t].gadget) != 0) return -2;
#ifdef DISKOS_TEST_OUTPUTS
        if(t == OUT_USB){
            g_dw.role_wait = 1;
            g_dw.role_at = lv_tick_get();
        }
#endif
    }
    if(out_seq_frame(OUT_WORKMODE) != 0) return -2;
    return 0;
}
/* V2.57: a paused local player keeps its PCM RUNNING (DECISIONS 2026-10-19); the a2 report proves the pause of this track */
static int out_paused_track(unsigned gen, const char *path){
    track_state_t r;
    unsigned serial, toggle, after;
    return ipc_resume_snapshot(&r, &serial, &toggle, &after) &&
           r.player_generation == gen && r.player_confirmed && !r.provisional &&
           r.have_track && r.state == 1 && !strcmp(r.path, path);
}
/* stock's Local reselect (0657 8) closes that PCM without starting it; the same send the receiver and Cast drains use */
static int out_drain_local(void *generation){
    unsigned gen = *(unsigned *)generation;
    if(fw_output_boot_query()) return ipc_send_cmd_for_generation(OUT_WORKMODE, gen);   /* V2.73: never to a player that replaced it */
    return modes_local_teardown(gen);
}
/* recovery-pending: retry the full internal sequence until it lands on the same live player connection */
static int out_key_settled(int allow_playing){
    if(!g_osw.key_pending) return 1;
    if(lv_tick_elaps(g_osw.key_tick) < OUT_QUIET_MS && !g_osw.key_probed)
        return 0;

    track_state_t r;
    unsigned report, toggle, after;
    int valid = ipc_resume_snapshot(&r, &report, &toggle, &after);
    if(g_osw.key_probed && valid && r.player_generation == g_osw.gen &&
       report != g_osw.key_report && ((allow_playing && r.state == 0) || r.state == 1 || r.state == 2)){
        g_osw.key_pending = 0;
        return r.state == 0 ? 2 : 1;
    }
    if(!g_osw.key_probed || lv_tick_elaps(g_osw.key_tick) >= OUT_QUIET_MS){
        if(!g_osw.key_probed) g_osw.key_report = report;
        g_osw.key_probed = 1;
        g_osw.key_tick = lv_tick_get();
        ipc_send_probe("02020008");
    }
    return 0;
}
static void out_rec_clear(void){ if(g_rec_tm){ lv_timer_del(g_rec_tm); g_rec_tm = NULL; } g_rec = 0; }
static void out_recover_tick(lv_timer_t *t){
    (void)t;
    if(ipc_generation() != g_rec_gen){ out_rec_clear(); out_set_state(OUT_INTERNAL); modes_ui_refresh(); return; }   /* a new player initialises itself */
    unsigned gen;
    if(!ipc_confirmed_snapshot(&gen) || gen != g_rec_gen ||
       ui_output_blocked() || !out_key_settled(0)){
        g_rec_quiet0 = g_rec_drain.quiet_since = 0;
        return;
    }
    int playing = ui_is_playing(), quiet = out_pcm_quiet();
    if(playing){
        g_rec_quiet0 = 0;
        g_rec_drain = (ho_drain){0};
        return;
    }
    track_state_t st; ipc_get_state(&st);   /* the loaded track now: a physical next key may have moved on since the switch */
    if(g_rec_drain.sent || (!playing && !quiet && out_paused_track(g_rec_gen, st.path))){   /* paused but RUNNING: close it first */
        g_rec_quiet0 = 0;
        int drained = ho_drain_step(&g_rec_drain, lv_tick_get(), playing, modes_receiver_quiet(), out_drain_local, &g_rec_gen);
        if(drained < 0) memset(&g_rec_drain, 0, sizeof g_rec_drain);   /* send failed: try again next tick */
        if(drained <= 0) return;
    } else if(!ho_quiet_step(&g_rec_quiet0, lv_tick_get(), playing, quiet, OUT_QUIET_MS)) return;
    if(ipc_send_automatic(OUT_SEQ[OUT_INTERNAL].route, g_rec_gen) != 0) return;
    if(!fw_output_boot_query()){
        if(OUT_SEQ[OUT_INTERNAL].settle_us) usleep(OUT_SEQ[OUT_INTERNAL].settle_us);
        if(ipc_send_automatic(OUT_SEQ[OUT_INTERNAL].gadget, g_rec_gen) != 0) return;
    }
    if(ipc_send_automatic(OUT_WORKMODE, g_rec_gen) == 0){
        out_rec_clear(); out_set_state(OUT_INTERNAL);
        ui_toast("Internal DAC restored"); modes_ui_refresh();
    }
}
static void out_rec_enter(void){
    out_set_state(OUT_INTERNAL);
    if(g_rec) return;
    g_rec = 1;
    g_rec_gen = g_osw.gen;
    g_rec_quiet0 = 0; memset(&g_rec_drain, 0, sizeof g_rec_drain);
    g_rec_tm = lv_timer_create(out_recover_tick, 500, NULL);
}
/* resume only the same track, and only if the seek and the play toggle were accepted */
static void out_resume(int moved){
    unsigned gen;
    if(!g_osw.was_playing || !ipc_confirmed_snapshot(&gen) ||
       gen != g_osw.gen || ui_output_blocked() || ui_is_playing()) return;
    if(g_osw.from == OUT_USB && (!moved || g_osw.target == OUT_INTERNAL)){
        if(moved) ui_toast("Local playback requested - press play");
        return;
    }
    track_state_t st; ipc_get_state(&st);
    if(!st.have_track || st.playback_token != g_osw.playback_token){
        ui_toast("Track changed - press play");
        return;
    }
    if(moved && (ipc_generation() != g_osw.gen || !st.have_track || strcmp(st.path, g_osw.path) != 0)){ ui_toast("Output switched - press play"); return; }
    if(moved && g_osw.pos > 0 &&
       ui_output_seek(g_osw.pos, g_osw.gen, &st) != 0){
        ui_toast("Couldn't resume - press play");
        return;
    }
    if(ipc_output_resume_toggle(g_osw.gen, g_osw.playback_token) != 0)
        ui_toast("Couldn't resume - press play");
}
#ifdef DISKOS_TEST_OUTPUTS
static int out_usb_role_is(const char *expected){
    FILE *f = fopen(OUT_USB_ROLE, "r");
    if(!f) return 0;
    char role[16], extra;
    int match = fscanf(f, "%15s %c", role, &extra) == 1 && !ferror(f) && !strcmp(role, expected);
    fclose(f);
    return match;
}
/* V2.57 checks card1 first and scans the ALSA list for USB-Audio. */
static int out_usb_single_stock_card(void){
    FILE *f = fopen(OUT_USB_CARD_LIST, "r");
    if(!f) return 0;
    char line[256], type[32];
    unsigned index;
    int usb = 0, card1 = 0, complete = 1;
    while(fgets(line, sizeof line, f)){
        if(!strchr(line, '\n')){ complete = 0; break; }
        if(sscanf(line, " %u [%*[^]]] : %31s", &index, type) != 2 ||
           strcmp(type, "USB-Audio")) continue;
        usb++;
        if(index == 1) card1 = 1;
    }
    int valid = complete && !ferror(f) && usb == 1 && card1;
    fclose(f);
    return valid;
}

int modes_usb_device_role(unsigned gen){
    return out_usb_role_is("device") && ipc_usb_peer_confirmed(gen);
}
int modes_usb_local_reset(unsigned gen){
    const out_seq_t *local = &OUT_SEQ[OUT_INTERNAL];
    if(ipc_send_automatic(local->route, gen) != 0) return -1;
    usleep(local->settle_us);
    if(ipc_send_automatic(local->gadget, gen) != 0) return -1;
    return ipc_send_automatic(OUT_WORKMODE, gen);
}
#define USB_ROLE_SETTLE_MS 1500u
#define USB_ROLE_VERIFY_MS 3000u

/* The host worker sleeps 1 s and reloads the request into its consumed byte
 * after the role and boost calls (V2.57 0x4e5bf0..0x4e5c24). A zero sent
 * before that reload can be swallowed. Allow a worker window before zero,
 * including a settle interval from the first host read if it appears late. */
static int dw_role_pending(void){
    if(!g_dw.role_wait) return 0;
    if(!g_dw.host_seen && out_usb_role_is("host")){
        g_dw.host_seen = 1;
        g_dw.role_at = lv_tick_get();
    }
    if(!g_dw.host_seen)
        return lv_tick_elaps(g_dw.role_at) < USB_ROLE_VERIFY_MS;
    if(lv_tick_elaps(g_dw.role_at) < USB_ROLE_SETTLE_MS) return 1;
    g_dw.role_wait = 0;
    return 0;
}

static int out_usb_id(const char *path, const char *format, unsigned *a, unsigned *b){
    FILE *f = fopen(path, "r");
    if(!f) return 0;
    char line[32], extra;
    int ok = fgets(line, sizeof line, f) && strchr(line, '\n') &&
             sscanf(line, format, a, b, &extra) == 2;
    fclose(f);
    return ok;
}
/* Record the observed enumeration, which can change even for the same DAC. */
static int out_usb_card(char card[128]){
    unsigned vid, pid, bus, dev;
    if(!out_usb_role_is("host") || !out_usb_single_stock_card() ||
       !out_usb_id(OUT_USB_CARD "/usbid", "%4x:%4x %c", &vid, &pid) ||
       !out_usb_id(OUT_USB_CARD "/usbbus", "%3u/%3u %c", &bus, &dev) || !bus || !dev ||
       access(OUT_USB_CARD "/pcm0p/info", R_OK) != 0) return 0;
    snprintf(card, 128, "card1 %u/%u %04x:%04x", bus, dev, vid, pid);
    return 1;
}
static void dw_reset(const char *result, int resume_local){
    g_dw.phase = DAC_RESET;
    g_dw.result = result;
    g_dw.resume_local = resume_local;
    g_dw.quiet0 = 0;
    g_dw.drain = (ho_drain){0};
    modes_ui_refresh();
}
static void dw_start(lv_timer_t *timer, unsigned gen){
    g_dw = (typeof(g_dw)){ .gen = gen, .t0 = lv_tick_get(), .tm = timer };
}
static int dw_same_track(const track_state_t *st){
    return st->have_track && g_dw.saved.have_track && st->player_generation == g_dw.gen &&
           st->playback_token == g_dw.saved.playback_token && !strcmp(st->path, g_dw.saved.path);
}
static void dw_sample(void){
    track_state_t st; ipc_get_state(&st);
    if(!st.have_track || !st.player_confirmed || st.provisional ||
       st.path_unavailable || st.player_generation != g_dw.gen)
        return;
    g_dw.saved = st;
}
/* 1 means the old position belongs to a different playback intent. */
static int dw_restore_position(void){
    if(!g_dw.restore_position) return 0;
    track_state_t st; ipc_get_state(&st);
    if(!dw_same_track(&st) || g_dw.transport != ipc_transport_seq()){
        g_dw.restore_position = 0;
        return 1;
    }
    if(st.position_ms == g_dw.saved.position_ms) return 0;
    return ui_output_seek(g_dw.saved.position_ms, g_dw.gen, &st) == 0 ? 0 : -1;
}

/* Reuse A2 evidence for an idempotent pause decision around the wire toggle.
 * A snapshot from before our toggle cannot authorize the interlock. */
static int dw_pause(int require_report){
    unsigned report;
    int state = ipc_usb_pause_state(g_dw.gen, &report);
    int pending = g_dw.pause_sent && (report == g_dw.pause_report ||
                  lv_tick_elaps(g_dw.pause_at) < OUT_QUIET_MS);
    if((state == 1 || state == 2) &&
       (!g_dw.pause_sent || report != g_dw.pause_report)){
        g_dw.pause_sent = 0;
        return 1;
    }
    if(state < 0 && !require_report && !g_dw.pause_sent && !ui_is_playing()) return 1;
    if(state == 0 && !pending){
        g_dw.locked = 0;  /* fresh evidence that playback got past the interlock */
        int rc = ipc_usb_pause(g_dw.gen, report);
        if(rc < 0) return -1;
        if(rc == 0){
            g_dw.pause_sent = 1;
            g_dw.pause_report = report;
            g_dw.pause_at = lv_tick_get();
            if(g_dw.restore_position) g_dw.transport = ipc_transport_seq();
        }
    }
    if(lv_tick_elaps(g_dw.probe_at) >= OUT_QUIET_MS){
        g_dw.probe_at = lv_tick_get();
        ipc_send_probe("02020008");
    }
    return 0;
}

static void dw_check_card(void){
    char card[128];
    int present = out_usb_card(card);
    if(g_dw.phase == DAC_READY){
        if(present && !strcmp(card, g_dw.card)){
            if(!g_dw.restore_position || ipc_transport_seq() != g_dw.transport){
                g_dw.restore_position = 0;
                dw_sample();
            }
            return;
        }
        track_state_t st; ipc_get_state(&st);
        if(!g_dw.restore_position && (st.position_ms > 0 || !dw_same_track(&st))) dw_sample();
        g_dw.phase = DAC_MISSING;
        g_dw.lost = 1;
        g_dw.t0 = lv_tick_get();
        g_dw.restore_position = g_dw.saved.have_track;
        g_dw.transport = ipc_transport_seq();
        ui_toast("USB DAC disconnected");
        present = 0; /* even a replacement already present must cross the pause/lock step */
    }
    if(lv_tick_elaps(g_dw.t0) >= OUT_DAC_WAIT_MS){
        int initial = g_dw.phase == DAC_ENUMERATE;
        dw_reset(initial ? "USB DAC not found" : "USB DAC disconnected", initial);
        return;
    }
    int returning = g_dw.phase == DAC_MISSING;
    if(returning){
        int paused = out_key_settled(1) ? dw_pause(1) : 0;
        if(paused < 0){
            dw_reset("Output state uncertain - recovering", 0);
            return;
        }
        if(!paused) return;
        if(!g_dw.locked){
            if(modes_beam_lock(g_dw.gen) != 0)
                dw_reset("Output state uncertain - recovering", 0);
            else
                g_dw.locked = 1;
            return;
        }
    }
    if(!present) return;
    int position = 0;
    if(returning){
        if(!modes_receiver_quiet()) return;
        if(modes_local_teardown(g_dw.gen) != 0) return;
        g_dw.locked = 0;
        position = dw_restore_position();
        if(position < 0){
            dw_reset("Couldn't resume - press play", 0);
            return;
        }
    }
    snprintf(g_dw.card, sizeof g_dw.card, "%s", card);
    g_dw.phase = DAC_READY;
    g_dw.lost = 0;
    if(!returning || position) dw_sample();
    if(position) ui_toast("Track changed - press play");
    else ui_toast(returning ? "USB DAC connected" : "USB DAC detected - press play");
    modes_ui_refresh();
}
static void dw_verify(int route, const char *result){
    g_dw.phase = DAC_VERIFY;
    g_dw.role_wait = 0;
    g_dw.final_route = route;
    g_dw.result = result;
    g_dw.t0 = lv_tick_get();
}
static void dw_tick(lv_timer_t *timer){
    (void)timer;
    if(g_osw.tm) return;
    unsigned gen;
    int ready = ipc_confirmed_snapshot(&gen);
    if(gen != g_dw.gen || !ready){
        g_dw.next_source = 0;
        g_osw.was_playing = 0;
        if(gen != g_dw.gen || g_dw.phase != DAC_RESET){
            g_dw.gen = gen;
            g_osw.gen = gen;
            g_osw.key_pending = 0;
            g_dw.locked = g_dw.restore_position = g_dw.pause_sent = 0;
            dw_reset("Internal DAC restored", 0);
        }
        if(!ready) return;
    }
    int role_pending = dw_role_pending();
    if(g_dw.phase == DAC_VERIFY){
        if(lv_tick_elaps(g_dw.t0) < USB_ROLE_SETTLE_MS) return;
        if(!modes_usb_device_role(gen)){
            if(lv_tick_elaps(g_dw.t0) >= USB_ROLE_VERIFY_MS)
                dw_reset(g_dw.result, 0);
            return;
        }
        int next = g_dw.next_source, resume = g_dw.resume_local;
        const char *result = g_dw.result;
        out_set_state(g_dw.final_route);
        lv_timer_del(g_dw.tm);
        g_dw.tm = NULL;
        modes_ui_refresh();
        if(result) ui_toast(result);
        if(resume && (g_osw.from == OUT_INTERNAL || g_dw.final_route == OUT_SPDIF)) out_resume(1);
        if(next && ipc_usb_peer_confirmed(gen)) ui_set_source_mode(next);
        return;
    }
    if(g_dw.phase != DAC_RESET){
        dw_check_card();
        return;
    }
    if(role_pending || !ui_local_playback_allowed() || ui_player_settling() ||
       ui_usb_gadget_bound() != 0 || !out_key_settled(1)) return;
    int quiet = out_pcm_quiet();
    if(dw_pause(!quiet) <= 0){
        g_dw.quiet0 = 0;
        g_dw.drain = (ho_drain){0};
        return;
    }
    if(g_dw.drain.sent || !quiet){
        track_state_t st; ipc_get_state(&st);
        if(!g_dw.drain.sent && !out_paused_track(gen, st.path)) return;
        g_dw.locked = 0;
        int drained = ho_drain_step(&g_dw.drain, lv_tick_get(), 0,
                                   modes_receiver_quiet(), out_drain_local, &g_dw.gen);
        if(drained < 0) g_dw.drain = (ho_drain){0};
        if(drained <= 0) return;
    } else if(!ho_quiet_step(&g_dw.quiet0, lv_tick_get(), 0, quiet, OUT_QUIET_MS)) return;
    if(modes_usb_local_reset(gen) == 0) dw_verify(OUT_INTERNAL, g_dw.result);
    else {
        g_dw.quiet0 = 0;
        g_dw.drain = (ho_drain){0};
    }
}
void modes_usb_notice(void){
    static unsigned checked_gen = UINT32_MAX;
    static uint32_t checked_at;
    if(!g_dw.tm){
        /* A new UI can attach to a player still driving host power. Adopt
         * only the responsibility to restore device role. */
        unsigned gen = ipc_generation();
        int v = fw_os_ver();
        if((v != 240 && v != 257) || modes_output_busy() || ui_get_source_mode() != 0 ||
           !ipc_confirmed_snapshot(&gen)) return;
        if(gen == checked_gen && lv_tick_elaps(checked_at) < 500) return;
        checked_gen = gen;
        checked_at = lv_tick_get();
        if(out_usb_role_is("host")){
            lv_timer_t *tm = lv_timer_create(dw_tick, 100, NULL);
            if(!tm) return;
            dw_start(tm, gen);
            g_dw.role_wait = g_dw.host_seen = 1;
            g_dw.role_at = checked_at;
            g_osw.gen = gen;
            dw_reset("Internal DAC restored", 0);
        }
        return;
    }
    if(g_dw.phase >= DAC_RESET) return;
    unsigned notice = ipc_usb_notice_seq();
    if(notice == g_dw.notice) return;
    g_dw.notice = notice;
    lv_timer_ready(g_dw.tm);
}
void modes_usb_hold_view(track_state_t *st){
    if(g_dw.tm && g_dw.restore_position && dw_same_track(st))
        st->position_ms = g_dw.saved.position_ms;
}
int modes_usb_playback_ready(void){
    if(!g_dw.tm) return 1;
    if(g_dw.gen == ipc_generation() && g_dw.phase == DAC_READY && !g_osw.tm) dw_check_card();
    if(g_dw.phase == DAC_READY && !modes_output_busy()) return 1;
    ui_toast(g_dw.lost ? "USB DAC disconnected" : "Switching output - try again");
    return 0;
}
int modes_usb_sleep_pause(void){
    if(g_osw.tm && (g_osw.target == OUT_USB || g_osw.from == OUT_USB)) return IPC_SEND_DEFERRED;
    if(!g_dw.tm) return ipc_send_cmd(OUT_PAUSE);
    if(!modes_output_busy() && g_dw.phase == DAC_READY) dw_check_card();
    if(modes_output_busy()) return IPC_SEND_DEFERRED;
    if(g_dw.phase == DAC_MISSING){
        unsigned report;
        int state = ipc_usb_pause_state(g_dw.gen, &report);
        return g_dw.locked && (state == 1 || state == 2) ? 0 : IPC_SEND_DEFERRED;
    }
    return dw_pause(1) > 0 ? 0 : IPC_SEND_DEFERRED;
}
int modes_usb_resume(void){
    if(!g_dw.tm || !g_dw.restore_position || ui_is_playing()) return 0;
    int position = dw_restore_position();
    if(position > 0){
        ui_toast("Track changed - press play");
        return -1;
    }
    if(position < 0 || ipc_output_resume_toggle(g_dw.gen, g_dw.saved.playback_token) != 0){
        ui_toast("Couldn't resume - press play");
        return -1;
    }
    g_dw.restore_position = 0;
    return 1;
}
#endif
/* a physical play/pause press the player handles itself: no resume of ours, and every quiet hold starts again */
void modes_output_external_transport(void){
    if(!g_osw.tm && !g_rec
#ifdef DISKOS_TEST_OUTPUTS
       && (!g_dw.tm || (g_dw.phase == DAC_READY && !dw_busy()))
#endif
    ) return;
    g_osw.was_playing = 0;
    g_osw.key_pending = 1;
    g_osw.key_probed = 0;
    g_osw.key_tick = lv_tick_get();
    g_osw.quiet0 = g_rec_quiet0 = 0;
#ifdef DISKOS_TEST_OUTPUTS
    g_dw.resume_local = 0;
    g_dw.quiet0 = 0;
    g_dw.drain = (ho_drain){0};
#endif
    g_osw.drain = (ho_drain){0};
    g_rec_drain = (ho_drain){0};
}
static int out_run(void){
    int target = g_osw.target;
#ifdef DISKOS_TEST_OUTPUTS
    /* Recheck after the quiet hold. No host command has been attempted if this fails. */
    if(target == OUT_USB && (!out_usb_capable() || ui_usb_gadget_bound() != 0)){
        ui_toast("Return to local playback first");
        return -1;
    }
    if(target == OUT_USB) dw_start(g_osw.tm, g_osw.gen);
#endif
    int rc = out_seq_send(target, g_osw.full);
#ifdef DISKOS_TEST_OUTPUTS
    if(target == OUT_USB){
        lv_timer_set_cb(g_dw.tm, dw_tick);
        if(rc == 0) out_set_state(OUT_USB);
        else dw_reset("Output switch failed - internal DAC restored", 1);
        return rc;
    }
    if(g_osw.from == OUT_USB){
        if(rc == 0){
            g_dw.resume_local = target == OUT_SPDIF;
            dw_verify(target, target == OUT_INTERNAL ? "Local playback requested - press play" : NULL);
        }
        else dw_reset("Output switch failed - internal DAC restored", 0);
        return rc;
    }
#endif
    if(rc == -1){ out_set_state(modes_output_route()); ui_toast("Couldn't switch output"); out_resume(0); modes_ui_refresh(); return -1; }
    if(rc == 0){
        out_set_state(target);
        if(target == OUT_SPDIF) g_spdif_chosen = g_osw.gen;
        out_resume(1); modes_ui_refresh(); return 0;
    }
    /* the route moved but the tail failed: back to the internal DAC; never end without 0657 8 landing */
    if(out_seq_send(OUT_INTERNAL, !fw_output_boot_query()) == 0){
        out_set_state(OUT_INTERNAL);
        ui_toast("Output switch failed - internal DAC restored");
        if(g_osw.from == OUT_INTERNAL) out_resume(1);
        modes_ui_refresh();
        return -1;
    }
    out_rec_enter();
    ui_toast("Output state uncertain - recovering");
    modes_ui_refresh();
    return -1;
}
static void osw_stop(const char *why, int resume){
    lv_timer_del(g_osw.tm); g_osw.tm = NULL;
#ifdef DISKOS_TEST_OUTPUTS
    if(g_osw.from == OUT_USB) g_dw.next_source = 0;
#endif
    out_set_state(modes_output_route());
    ui_toast(why);
    if(resume) out_resume(0);
    modes_ui_refresh();
}
static void osw_tick(lv_timer_t *t){
    (void)t;
    track_state_t st; ipc_get_state(&st);
    if(ipc_generation() != g_osw.gen){ osw_stop("Player restarted - try again", 0); return; }
    if(strcmp(st.path, g_osw.path) != 0){ osw_stop("Track changed - try again", 0); return; }
    if(lv_tick_elaps(g_osw.t0) >= OUT_WAIT_MS){ osw_stop("Player is busy - try again", 0); return; }   /* deadline first: a late tick never routes, even with the hold complete */
    const char *why = ui_output_blocked();
    if(why){ osw_stop(why, g_osw.was_playing); return; }
    if(!out_key_settled(0)) return;
    int playing = ui_is_playing();
    int quiet = out_pcm_quiet();
    if(g_osw.drain.sent || (!playing && !quiet &&
                             out_paused_track(g_osw.gen, g_osw.path))){   /* V2.57 paused + RUNNING: Local reselect, then a closed hold */
        g_osw.quiet0 = 0;
        int drained = ho_drain_step(&g_osw.drain, lv_tick_get(), playing,
                                    modes_receiver_quiet(), out_drain_local, &g_osw.gen);
        if(drained < 0){ osw_stop("Couldn't stop the output", 0); return; }
        if(!drained) return;
    } else if(!ho_quiet_step(&g_osw.quiet0, lv_tick_get(), playing,
                             quiet, OUT_QUIET_MS)){   /* shared with the Cast handoff */
        return;
    }
#ifdef DISKOS_TEST_OUTPUTS
    if(g_osw.from == OUT_USB && dw_role_pending()) return;
#endif
    lv_timer_t *timer = g_osw.tm;
    out_run();
    g_osw.tm = NULL;
#ifdef DISKOS_TEST_OUTPUTS
    if(g_dw.tm != timer) lv_timer_del(timer);
#else
    lv_timer_del(timer);
#endif
}
static int out_switch(int target, int via_mode);
/* 16b: an explicit local output selection while a Cast session exists ends the session first (the existing user-stop path: receiver STOP, serving
 * revoked, release), then runs the same switch. The user sees "Stopping beam to switch output", then the normal switch toasts. Bounded by CP_WAIT_MS
 * (the machine's own STOP wait is 4 s); if the session is still there then, nothing is switched and the route is reported as it is. */
#define CP_WAIT_MS 6000u
static void cp_tick(lv_timer_t *t){
    (void)t;
    if(ui_cast_session_active() && lv_tick_elaps(g_cp.t0) < CP_WAIT_MS) return;
    int target = g_cp.target, via = g_cp.via_mode, still = ui_cast_session_active();
    lv_timer_del(g_cp.tm); g_cp.tm = NULL;
    if(still){ out_set_state(modes_output_route()); ui_toast("Couldn't switch output"); modes_ui_refresh(); return; }
    out_switch(target, via);
}
static int cast_then_switch(int target, int via_mode){
    g_cp.target = target; g_cp.via_mode = via_mode; g_cp.t0 = lv_tick_get();
    g_cp.tm = lv_timer_create(cp_tick, 100, NULL);
    if(!g_cp.tm) return -1;
    ui_cast_end_request();
    ui_toast("Stopping beam to switch output");
    return 0;
}
static int out_switch(int target, int via_mode){
    if(target < OUT_INTERNAL || target > OUT_USB) return -1;
    if(modes_output_busy()){ ui_toast("Switching..."); return -1; }
    if(target == OUT_USB){
#ifdef DISKOS_TEST_OUTPUTS
        if(!out_usb_capable()){ ui_toast("Not available on this firmware"); return -1; }
        if(ui_usb_gadget_bound() != 0){ ui_toast("Return to local playback first"); return -1; }
        if(g_dw.tm) return 0;   /* already monitoring this selection */
#else
        return -1;
#endif
    }
#ifdef DISKOS_TEST_OUTPUTS
    if(g_dw.tm && g_dw.phase == DAC_MISSING && !g_dw.locked){
        ui_toast("Switching..."); return -1;
    }
#endif
    if(ui_cast_session_active()) return cast_then_switch(target, via_mode);
    unsigned gen = ipc_generation();
    const char *why = ui_output_blocked();
    if(why){ out_set_state(modes_output_route()); ui_toast(why); return -1; }
    int was_playing = ui_is_playing();
    track_state_t st; ipc_get_state(&st);
    if(!was_playing && !out_pcm_quiet() &&
       !out_paused_track(gen, st.path)){
        out_set_state(modes_output_route());
        ui_toast("Player is busy - try again");
        return -1;
    }
    memset(&g_osw, 0, sizeof g_osw);
    g_osw.from = modes_output_route();
    g_osw.target = target; g_osw.was_playing = was_playing;
    g_osw.full = !fw_output_boot_query() &&   /* V2.73: always the stock 2-frame form */
                 (via_mode || target == OUT_USB || modes_output_route() == OUT_USB);   /* Settings toggle = stock's 2-frame form, except to/from USB */
    g_osw.gen = gen; g_osw.pos = st.have_track ? st.position_ms : 0;
    g_osw.playback_token = st.playback_token;
    snprintf(g_osw.path, sizeof g_osw.path, "%s", st.have_track ? st.path : "");
#ifdef DISKOS_TEST_OUTPUTS
    if(g_osw.from == OUT_USB && g_dw.phase == DAC_MISSING && (g_dw.locked || g_dw.pause_sent))
        was_playing = g_osw.was_playing = 0;
#endif
    if(was_playing && out_seq_frame(OUT_PAUSE) != 0){ out_set_state(modes_output_route()); ui_toast("Player is busy - try again"); return -1; }
    g_osw.t0 = lv_tick_get();
    g_osw.tm = lv_timer_create(osw_tick, 100, NULL);
    return 0;
}
int modes_output_switch(int target){ return out_switch(target, 0); }
int modes_output_mode_switch(int target){ return out_switch(target, 1); }
#ifdef DISKOS_TEST_OUTPUTS
int modes_usb_leave(int next_source){
    int rc = modes_output_mode_switch(OUT_INTERNAL);
    if(rc == 0) g_dw.next_source = next_source;
    return rc;
}
#endif
/* OUTPUT-ROUTE-END */
int modes_pcm_quiet(void){ return out_pcm_probe(1); }   /* Cast requires every playback PCM explicitly closed */

/* Actions are independent of row order in production and test layouts. */
static int shown_mode(int src){ return mode_row(src == 0 && modes_output_route() == OUT_USB ? SOURCE_USB_AUDIO : src); }

static void mark_selected_mode(int cur){
    for(int i=0;i<N_MODES;i++){
        if(g_check[i]){ lv_label_set_text(g_check[i], i==cur ? LV_SYMBOL_OK : "");
                        lv_obj_set_style_text_color(g_check[i], ui_current_accent(), 0); }  /* track accent changes */
        if(g_row[i]){   /* selected row gets an accent ring + slightly lifted fill */
            lv_obj_set_style_border_width(g_row[i], i==cur ? 2 : 0, 0);
            lv_obj_set_style_border_color(g_row[i], ui_current_accent(), 0);
            lv_obj_set_style_bg_color(g_row[i], (i==cur ? TC(SURFACE_SELECTED) : TC(SURFACE)), 0);
        }
    }
}
static void mark_selected(void){ mark_selected_mode(ui_source_switch_failed() ? -1 : shown_mode(ui_get_source_mode())); }
/* an output switch finished, failed or recovered (or the player restarted): show the real route in the picker and Settings */
static void mark_pending(int row);
static void modes_ui_refresh(void){
#ifdef DISKOS_TEST_OUTPUTS
    if(g_dw.tm && g_dw.phase >= DAC_RESET){ mark_pending(mode_row(0)); setting_detail_refresh(); setlist_refresh(); return; }
#endif
    if(g_rec) mark_pending(mode_row(0));
    else mark_selected();
    setting_detail_refresh();
    setlist_refresh();
}


static uint32_t g_last_switch = 0;   /* debounce: a switch takes a few seconds to apply in the player */

/* Pending state: the tapped row shows a "switching" glyph (not the confirmed checkmark) while the
 * gadget switch is in flight - there is no source-mode completion readback, so after the switch
 * window we settle to the selection best-effort (matches the honest "Switching..." toast). */
static void mark_pending(int m){
    for(int i=0;i<N_MODES;i++){
        if(g_check[i]){ lv_label_set_text(g_check[i], i==m ? LV_SYMBOL_REFRESH : "");
                        lv_obj_set_style_text_color(g_check[i], ui_current_accent(), 0); }
        if(g_row[i]){   /* highlight the row being switched to */
            lv_obj_set_style_border_width(g_row[i], i==m ? 2 : 0, 0);
            lv_obj_set_style_border_color(g_row[i], ui_current_accent(), 0);
            lv_obj_set_style_bg_color(g_row[i], (i==m ? TC(SURFACE_SELECTED) : TC(SURFACE)), 0);
        }
    }
}

static lv_timer_t *g_settle = NULL;
static int g_pending_mode = -1;   /* the mode a switch is settling to (so reopening the screen keeps showing "switching") */
/* M17: after the switch window, settle to the CONFIRMED mode read from the real USB gadget state,
 * not a blind assumption. If the gadget shows the switch didn't take, reflect reality + say so. */
static void settle_cb(lv_timer_t *t){
    (void)t;
    if(modes_output_busy()) return;   /* an output switch is waiting (pause, USB DAC, Cast stop) or recovering */
    if(ui_source_switch_pending()) return;
    if(lv_tick_elaps(g_last_switch) < 3200) return;
    lv_timer_del(g_settle); g_settle = NULL;
    int intended = g_pending_mode; g_pending_mode = -1;
    if(ui_source_switch_failed()){ mark_selected_mode(-1); return; }
    /* M17: DISPLAY the ACTUAL gadget state (read-only) instead of a blind timer assumption. Do NOT
     * mutate the intent mirror (g_source_mode) - it also guards coldplug, and a transient mid-transition
     * sample must not flip that guard. */
    int show = (intended >= 0) ? intended : ui_get_source_mode();
    if(intended == 0 || intended == 1 || intended == 3){   /* USB gadget modes are readback-confirmable */
        int actual = ui_detect_source_mode();
        show = actual;
        if(actual != intended) ui_toast("Mode didn't switch");
    }
    /* intended == 2 (BT receiving) is gadget-invisible and needs a phone to connect - no reliable
     * readback here, so show the intent without asserting a false confirmation. */
    if(intended == SOURCE_USB_AUDIO || intended == SOURCE_AIRPLAY) show = ui_get_source_mode();   /* USB Audio: not visible in the gadget state; the route we last set decides */
    mark_selected_mode(shown_mode(show));
}

static void row_cb(lv_event_t *e){
    if(lv_event_get_code(e)!=LV_EVENT_CLICKED) return;
    int m = (int)(uintptr_t)lv_event_get_user_data(e);
    /* Serialise: ignore taps while the previous switch is still applying (the player's gadget
     * state-machine is asynchronous). NB we do NOT early-return on "same mode" - re-issuing must
     * always be allowed so Local works as a recover even if our cached mode is stale. */
    if(g_last_switch && lv_tick_elaps(g_last_switch) < 3000){ ui_toast("Switching..."); return; }
    if(fw_os_ver() == 273 && fw_beam_interlock() && ui_cast_session_active()){ ui_toast("Stop beaming to change this"); return; }   /* V2.73: no 06d5 while the beam lock is on */
    if(m == SOURCE_USB_AUDIO){   /* USB Audio: an output route of the Local source, not a source mode */
        if(modes_output_mode_switch(OUT_USB) == 0){
            g_last_switch = lv_tick_get();
            g_pending_mode = m; mark_pending(mode_row(m));
            if(g_settle) lv_timer_del(g_settle);
            g_settle = lv_timer_create(settle_cb, 500, NULL);
            ui_toast("Switching to USB audio output");
        }
        return;
    }
    if(m == 0 && (ui_receiver_active() || ui_receiver_exit_needs_confirm())){
        ui_receiver_return();
        return;
    }
    if(m == 0 && ui_local_on_bt()){ ui_toast("Bluetooth output is active"); return; }   /* already chosen: keep the headphones */
    if(m == 0 && (
#ifdef DISKOS_TEST_OUTPUTS
       modes_output_busy() ||
#endif
       modes_output_route() != OUT_INTERNAL) &&
       (fw_os_ver() != 273 || ui_get_source_mode() == 0)){   /* V2.73: 06d5 keeps SPDIF, so another source returns to Local first */
        if(modes_output_mode_switch(OUT_INTERNAL) == 0){
            g_last_switch = lv_tick_get();
            g_pending_mode = 0; mark_pending(mode_row(0));
            if(g_settle) lv_timer_del(g_settle);
            g_settle = lv_timer_create(settle_cb, 500, NULL);
            ui_toast("Switching to local playback");
        }
        return;
    }
    if(ui_set_source_mode(m) == 0){
        g_last_switch = lv_tick_get();
        g_pending_mode = m;
        mark_pending(mode_row(m));      /* async switch in flight: show "switching", not a confirmed selection */
        if(g_settle) lv_timer_del(g_settle);
        g_settle = lv_timer_create(settle_cb, 500, NULL);   /* settle to the checkmark after the switch window */
        /* honest wording: the frames are queued; the async switch completes a moment later. */
        if(ui_get_source_mode() != -1){
            switch(m){
                case 0: ui_toast("Switching to local playback"); break;
                case 1: ui_toast("Switching to USB DAC"); break;
                case 2: ui_toast("Switching to Bluetooth receiving"); break;
                case 3: ui_toast("Switching to USB storage"); break;
            }
        }
    }
}

void modes_open(void){
#ifdef DISKOS_TEST_OUTPUTS
    if(g_dw.tm && g_dw.phase >= DAC_RESET) mark_pending(mode_row(0));
    else
#endif
    if(g_rec) mark_pending(mode_row(0));
    else if(g_settle && g_pending_mode >= 0) mark_pending(mode_row(g_pending_mode));
    else mark_selected();
    screen_show(SCR_WORKMODE);
}

void modes_fit_rows(void){
    if(g_rows_fitted) return;
    g_rows_fitted = true;
    for(int i=0;i<N_MODES;i++){
        lv_obj_t *row = g_row[i];
        if(!row) continue;
        lv_obj_t *nm = lv_obj_get_child(row, 0);
        lv_obj_t *sb = lv_obj_get_child(row, 1);

        int name_width = lv_obj_get_style_width(nm, 0);
        theme_label_fit(nm, tr(MODES[i].name), lv_obj_get_style_text_font(nm, 0), name_width);
        int nh = lv_font_get_line_height(lv_obj_get_style_text_font(nm, 0));
        int sh = 2 * lv_font_get_line_height(lv_obj_get_style_text_font(sb, 0));
        lv_obj_set_height(sb, sh);
        if(lv_obj_has_flag(sb, LV_OBJ_FLAG_HIDDEN)){
            lv_obj_set_y(nm, (52 - nh) / 2);
        } else {
            int h = LV_MAX(60, nh + sh + 2 * 5);
            int y = (h - nh - sh) / 2;
            lv_obj_set_height(row, h);
            lv_obj_set_y(nm, y);
            lv_obj_set_y(sb, y + nh);
        }
    }
}

void modes_create(lv_obj_t *root){
    g_rows_fitted = false;
    if(cfg_get_int("spdif", 0)) cfg_set_int("spdif", 0);   /* the route is per player run: a fresh UI has not switched anything */
    lv_obj_set_style_bg_color(root, TC(CANVAS), 0);
    lv_obj_set_style_bg_opa(root, LV_OPA_COVER, 0);

    /* back button (kept out of the clipped top-left corner) */
    ui_header(root, tr("Source"));

    /* vertical list of mode rows */
    lv_obj_t *col = lv_obj_create(root);
    lv_obj_remove_style_all(col);
    lv_obj_set_size(col, 260, 176); lv_obj_set_pos(col, 50, 100);
    lv_obj_set_style_pad_bottom(col, 44, 0);   /* last mode row scrolls clear of the round bezel */
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(col, 6, 0);
    lv_obj_set_scroll_dir(col, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(col, LV_SCROLLBAR_MODE_OFF);

    for(int i=0;i<N_MODES;i++){
        g_row[i] = g_check[i] = NULL;
        if(MODES[i].action == SOURCE_AIRPLAY && !receiver_available()) continue;
        lv_obj_t *row = lv_button_create(col);
        kit_tag(row, KIT_ROW);
        g_row[i] = row;
        lv_obj_remove_style_all(row);
        int subtitle = MODES[i].action != 0 && MODES[i].action != 2;
        lv_obj_set_size(row, 260, subtitle ? 60 : 52);
        lv_obj_set_style_radius(row, 12, 0);
        lv_obj_set_style_bg_color(row, TC(SURFACE), 0);
        lv_obj_set_style_bg_opa(row, LV_OPA_COVER, 0);
        lv_obj_set_style_bg_color(row, TC(SURFACE_PRESSED), LV_STATE_PRESSED);
        ui_on(row, row_cb, LV_EVENT_CLICKED, (void*)(uintptr_t)MODES[i].action, "modes.row", UI_CORE);

        /* Both text lines end before the shared 40 px selection column. */
        const int text_width = 260 - 16 - 40;
        lv_obj_t *nm = lv_label_create(row);
        kit_tag(nm, KIT_ROW_TEXT);
        lv_label_set_text(nm, tr(MODES[i].name));
        lv_obj_set_pos(nm, 16, subtitle ? 7 : 16);
        lv_obj_set_style_text_font(nm, TF(UI_16), 0);
        lv_obj_set_width(nm, text_width);
        theme_label_one_line(nm);
        lv_obj_set_style_text_color(nm, TC(TEXT_PRIMARY), 0);

        lv_obj_t *sb = lv_label_create(row);
        kit_tag(sb, KIT_ROW_SUB);
        lv_label_set_text(sb, tr(MODES[i].sub));
        lv_obj_set_pos(sb, 16, 25);
        lv_obj_set_width(sb, text_width);
        lv_label_set_long_mode(sb, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_line_space(sb, 0, 0);
        lv_obj_set_style_text_font(sb, TF(UI_12), 0);
        lv_obj_set_height(sb, 2 * lv_font_get_line_height(TF(UI_12)));
        lv_obj_set_style_text_color(sb, TC(TEXT_MUTED), 0);
        if(!subtitle) lv_obj_add_flag(sb, LV_OBJ_FLAG_HIDDEN);

        g_check[i] = lv_label_create(row);
        lv_label_set_text(g_check[i], "");
        lv_obj_align(g_check[i], LV_ALIGN_RIGHT_MID, -14, 0);
        lv_obj_set_style_text_color(g_check[i], ui_current_accent(), 0);
        lv_obj_set_style_text_font(g_check[i], TF(UI_18), 0);
    }
    mark_selected();
}
