/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Power settings and the SD-safe shutdown (see power.h for the stock facts this is built on). */
#include "power.h"
#include "sdio.h"
#ifdef POWER_CORE_ONLY
#define N_(s) s                /* the host test build carries no catalog (i18n.h) */
#else
#include "i18n.h"   /* N_(): the notices are catalog keys */
#endif
#include <stdio.h>
#include <string.h>
#include "sqlite3.h"

/* ---- option tables and frames ------------------------------------------------------------------------------------ */
/* Stock's Idle poweroff menu (V2.57 mq_ui 0x46e298 jump table): Off, 5, 10, 30, 60, 90, 120 minutes, sent as seconds. */
static const int IDLE_SECS[POWER_IDLE_N] = { 0, 300, 600, 1800, 3600, 5400, 7200 };
static const char *const IDLE_LABEL[POWER_IDLE_N] = { "Off", "5 min", "10 min", "30 min", "60 min", "90 min", "120 min" };

int power_idle_secs(int idx){ return (idx >= 0 && idx < POWER_IDLE_N) ? IDLE_SECS[idx] : -1; }
int power_idle_idx_from_secs(int secs){
    for(int i = 0; i < POWER_IDLE_N; i++) if(IDLE_SECS[i] == secs) return i;
    return -1;
}
const char *power_idle_label(int idx){ return (idx >= 0 && idx < POWER_IDLE_N) ? IDLE_LABEL[idx] : "?"; }

int power_frame_sleep(char *buf, size_t n, int secs){
    if(secs < 0 || secs > 0xFFFF) return -1;
    return snprintf(buf, n, "0806000C%04X", (unsigned)secs) > 0 ? 0 : -1;
}
int power_frame_idle(char *buf, size_t n, int idx){
    int s = power_idle_secs(idx);
    if(s < 0) return -1;
    return snprintf(buf, n, "0664000C%04X", (unsigned)s) > 0 ? 0 : -1;
}
int power_frame_charge(char *buf, size_t n, int on){
    return snprintf(buf, n, "0808000C%04X", on ? 1u : 0u) > 0 ? 0 : -1;
}
int power_apply_charge_via(int (*send)(const char *), int on){
    char f[16];
    if(!send || power_frame_charge(f, sizeof f, on) != 0) return -1;
    return send(f) == 0 ? 0 : -1;
}

/* The player's battery task (0x4e2f9c): raw >= 551 is "too high", a leading '-' is "too low". */
int power_temp_state(int tenths_c){ return tenths_c >= 551 ? 1 : (tenths_c < 0 ? 2 : 0); }
const char *power_temp_msg(int state){
    return state == 1 ? N_("Temperature too high") : (state == 2 ? N_("Temperature too low") : NULL);
}

int power_charging_decide(int report, long current_now){
    if(report == 0 || report == 1) return report;
    return current_now == POWER_CURRENT_UNREADABLE ? -1 : current_now > 0;
}
int power_battery_charging_decide(int state, long current_now){
    if(current_now == POWER_CURRENT_UNREADABLE) return -1;
    return current_now > 0 ? 1 : state;   /* zero or a negative (discharging) reading: the report state decides */
}

int power_read_sysconfig(const char *db_path, const char *column){
    const char *sql = NULL;
    if(column && !strcmp(column, "POWER_SAVE")) sql = "SELECT POWER_SAVE FROM SYSCONFIG WHERE ID=1;";
    else if(column && !strcmp(column, "CHARGE_PROTECT")) sql = "SELECT CHARGE_PROTECT FROM SYSCONFIG WHERE ID=1;";
    else if(column && !strcmp(column, "PLAY_GAP")) sql = "SELECT PLAY_GAP FROM SYSCONFIG WHERE ID=1;";
    if(!sql || !db_path) return -1;
    sqlite3 *c = NULL; int v = -1;
    if(sqlite3_open_v2(db_path, &c, SQLITE_OPEN_READONLY, NULL) == SQLITE_OK){
        sqlite3_busy_timeout(c, 200);
        sqlite3_stmt *st = NULL;
        if(sqlite3_prepare_v2(c, sql, -1, &st, NULL) == SQLITE_OK){
            if(sqlite3_step(st) == SQLITE_ROW && sqlite3_column_type(st, 0) == SQLITE_INTEGER){
                int x = sqlite3_column_int(st, 0);
                if(x >= 0) v = x;
            }
            sqlite3_finalize(st);
        }
    }
    if(c) sqlite3_close(c);
    return v;
}

/* ---- battery policy (no LVGL or device I/O) ---- */
int power_battery_sample(pw_battery_t *s, uint32_t now, int cap, int charging){
    if(cap < 0 || cap > 100 || (charging != 0 && charging != 1)){
        s->counting = s->fired = 0;
        return 0;
    }
    s->sampled = now;
    if(cap > 0 || charging){ s->counting = s->fired = 0; }
    if(cap <= 98){ s->full = 0; if(!charging) s->charging_seen = 0; }
    if(charging){
        s->charging_seen = 1;
        if(cap >= 12) s->warned &= ~PW_BAT_LOW10;
        if(cap >= 7) s->warned &= ~PW_BAT_LOW5;
    }
    if(cap == 100 && s->charging_seen && !s->full){ s->full = 1; return PW_BAT_FULL; }
    if(charging) return 0;
    if(cap == 0){
        s->warned |= PW_BAT_LOW10 | PW_BAT_LOW5;
        if(!s->counting && !s->fired){ s->counting = 1; s->started = now; }
        return 0;
    }
    if(cap <= 5){
        unsigned was = s->warned;
        s->warned |= PW_BAT_LOW10 | PW_BAT_LOW5;
        return (was & PW_BAT_LOW5) ? 0 : PW_BAT_LOW5;
    }
    if(cap <= 10 && !(s->warned & PW_BAT_LOW10)){ s->warned |= PW_BAT_LOW10; return PW_BAT_LOW10; }
    return 0;
}
int power_battery_seconds(const pw_battery_t *s, uint32_t now){
    uint32_t elapsed = now - s->started;
    return !s->counting || elapsed >= 30000u ? 0 : (int)((30000u - elapsed + 999u) / 1000u);
}
int power_battery_due(pw_battery_t *s, uint32_t now, int immediate){
    if(!s->counting) return 0;
    if(now - s->sampled > 6000u){ s->counting = s->fired = 0; return 0; }
    if(!immediate && now - s->started < 30000u) return 0;
    s->counting = 0; s->fired = 1;
    return 1;
}

/* ---- idle power-off run by diskOS ---- */
static unsigned g_power_holds;
void power_set_hold(unsigned source, int on){
    source &= POWER_HOLD_RECEIVER | POWER_HOLD_CAST | POWER_HOLD_AIRPLAY | POWER_HOLD_EXTERNAL | POWER_HOLD_CHARGEOFF;
    if(on) g_power_holds |= source;
    else g_power_holds &= ~source;
}
static int power_idle_playing(int playing){ return playing || g_power_holds != 0; }

static struct { uint32_t since; int started, fired; } g_idle;
void power_idle_reset(void){ memset(&g_idle, 0, sizeof g_idle); }
int power_idle_tick(uint32_t now, uint32_t limit_secs, int playing, uint32_t last_input, int (*request)(void)){
    if(limit_secs == 0 || playing){ g_idle.started = 0; g_idle.fired = 0; return 0; }
    if(!g_idle.started){ g_idle.started = 1; g_idle.fired = 0; g_idle.since = now; }
    if((int32_t)(last_input - g_idle.since) > 0 && (int32_t)(now - last_input) >= 0){ g_idle.since = last_input; g_idle.fired = 0; }   /* input restarts it */
    if(g_idle.fired || now - g_idle.since < limit_secs * 1000u) return 0;
    g_idle.fired = 1;
    if(request && request() != 0){ g_idle.since = now; g_idle.fired = 0; }   /* refused: try again after another period */
    return 1;
}
void power_takeover_reset(pw_take_t *t){ t->sent = 0; }
int power_takeover_step(pw_take_t *t, int (*read_secs)(void), int (*send)(const char *), int *stock_secs){
    if(!t || !read_secs || !send) return -1;
    int s = read_secs();
    if(t->sent){
        if(s == 0) return 1;              /* the player's setter ran: confirmed off */
        if(s > 0) t->sent = 0;            /* still on: send again below */
        else return 0;                    /* unreadable: keep waiting */
    }
    int prev = stock_secs ? *stock_secs : 0;
    if(stock_secs && s > 0) *stock_secs = s;   /* remember stock's value for a later restore; diskOS's own setting is untouched */
    int r = send("0664000C0000");
    if(r != 0){ if(stock_secs) *stock_secs = prev; return r > 0 ? 0 : -1; }
    t->sent = 1;
    return 0;
}

/* ---- sleep timer expiry ------------------------------------------------------------------------------------------ */
pw_sleep_act_t power_sleep_decide(uint32_t armed_ms, uint32_t elapsed_ms, int guarded, int playing, int action){
    if(!armed_ms || elapsed_ms < armed_ms) return PW_SLEEP_WAIT;
    if(action == POWER_SLEEP_SHUTDOWN) return PW_SLEEP_SHUTDOWN;   /* not a toggle: the seek guard does not apply */
    if(guarded) return PW_SLEEP_WAIT;
    return playing ? PW_SLEEP_PAUSE : PW_SLEEP_DISARM;
}

/* ---- SD-safe shutdown -------------------------------------------------------------------------------------------- */
/* Checked requests and stock announcements share one owner. The stock warning
 * cannot be stopped and only permits a best-effort drain and flush. */
static struct { power_ops_t ops; pw_phase_t phase; uint32_t t0; int cancel_sent; int announced; int keep_closed; int bad; uint32_t bad_t0; } g_pw;
static unsigned g_ann_gen; static int g_ann_set;   /* the player generation power_shutdown_announced last acted for */
/* charge-off mode's own hold on the card (POWER_CHARGEOFF_CLOSES_CARD only; see power.h) */
static struct { power_ops_t ops; pw_chg_card_t st; uint32_t t0; } g_chg;

static struct {
    power_close_ops_t ops;
    int active, restart, restore, retired, recover, result;
} g_close;

static void close_no_reopen(void *ctx){ (void)ctx; }
static void close_release_mount(void){
    if(g_close.ops.release) g_close.ops.release(g_close.ops.base.ctx);
}
static void close_notice(const char *msg){ g_close.ops.base.toast(g_close.ops.base.ctx, msg); }
static void close_finish_failure(int timeout){
    void *ctx = g_close.ops.base.ctx;
    int recover = !g_pw.keep_closed && g_chg.st == PW_CHG_CARD_OPEN;
    int open = recover && !g_close.retired && g_close.ops.reopen(ctx);
    g_close.recover = recover && g_close.retired;
    g_pw.cancel_sent = 1;
    g_pw.phase = open ? PW_OFF : PW_PROTECTED;
    if(open){
        g_close.ops.base.quiesce_end(ctx);
        g_close.active = 0;
    }
    if(!g_close.retired) close_release_mount();
    if(g_pw.keep_closed && g_close.ops.base.failed) g_close.ops.base.failed(ctx);
    power_idle_reset();
    const char *message;
    if(g_pw.keep_closed) message = N_("SD access paused. Connect power.");
    else if(timeout && g_close.restart) message = open ? N_("SD close timed out. Restart cancelled.") :
                                                       N_("SD close timed out. Restart cancelled.\nSD access paused.");
    else if(timeout) message = open ? N_("SD close timed out. Shutdown cancelled.") :
                                     N_("SD close timed out. Shutdown cancelled.\nSD access paused.");
    else if(g_close.restart) message = open ? N_("SD card busy. Restart cancelled.") :
                                             N_("SD card busy. Restart cancelled.\nSD access paused.");
    else message = open ? N_("SD card busy. Shutdown cancelled.") :
                          N_("SD card busy. Shutdown cancelled.\nSD access paused.");
    close_notice(message);
}
static void close_stop_worker(void){
    g_close.ops.cancel(g_close.ops.base.ctx);
    g_close.retired = 1;
}
int power_close_begin(const power_close_ops_t *ops, int restart, int battery){
    if(g_pw.phase != PW_OFF || g_close.retired || g_chg.st != PW_CHG_CARD_OPEN) return -1;
    pw_close_start_t r = ops->reserve(ops->base.ctx);
    if(r != PW_CLOSE_READY){
        const char *m = r == PW_CLOSE_USB ? N_("Eject on your computer, then leave USB Storage.") :
                        r == PW_CLOSE_HELD ? N_("SD access paused.") :
                        r == PW_CLOSE_LOCAL ? N_("Return to Local first") :
                        restart ? N_("SD card busy. Restart cancelled.") : N_("SD card busy. Shutdown cancelled.");
        ops->base.toast(ops->base.ctx, m);
        return -1;
    }
    g_close.ops = *ops;
    g_close.active = 1; g_close.restart = restart; g_close.restore = 0; g_close.result = 0;
    g_pw.ops = ops->base; g_pw.announced = 0; g_pw.keep_closed = battery; g_pw.cancel_sent = 0;
    g_pw.ops.quiesce_begin(g_pw.ops.ctx);
    g_pw.phase = PW_DRAIN;
    g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
    if(ops->base.end_beams) ops->base.end_beams(ops->base.ctx);
    close_notice("Closing SD card...");
    return 0;
}

static uint32_t pw_elapsed(void){ return g_pw.ops.now_ms(g_pw.ops.ctx) - g_pw.t0; }
static pw_phase_t close_tick(void){
    void *ctx = g_close.ops.base.ctx;
    if(g_close.retired && g_close.ops.poll(ctx)){
        g_close.retired = 0;               /* ignore the result, including late success */
        if(g_close.recover && !g_pw.announced && g_chg.st == PW_CHG_CARD_OPEN && g_close.ops.reopen(ctx)){
            g_close.ops.base.quiesce_end(ctx);
            g_close.active = 0; g_pw.phase = PW_OFF;
        }
        g_close.recover = 0;
        close_release_mount();
    }
    if(!g_close.active) return g_pw.phase;
    int valid = g_pw.phase == PW_PROTECTED ? 0 : g_close.ops.valid(ctx);
    if(valid < 0) return g_pw.phase;   /* the stock announcement poll takes over on the next pass */
    switch(g_pw.phase){
    case PW_DRAIN: {
        int drained = valid ? g_close.ops.base.drained(ctx) : -1;
        if(drained == -1) close_finish_failure(0);
        else if(pw_elapsed() >= POWER_CLOSE_DRAIN_MS) close_finish_failure(drained != 0);
        else if(drained > 0 && g_close.ops.start(ctx, 0) != 0) close_finish_failure(0);
        else if(drained > 0){ g_pw.phase = PW_SYNC; g_pw.t0 = g_pw.ops.now_ms(ctx); }
        break;
    }
    case PW_SYNC: {
        int timeout = pw_elapsed() >= POWER_SYNC_MS;
        if(timeout || !valid){
            if(!g_close.result) close_stop_worker();
            close_finish_failure(timeout);
            break;
        }
        int result = g_close.result ? g_close.result : g_close.ops.poll(ctx);
        if(!result) break;
        if(g_close.restore){ close_finish_failure(0); break; }
        if((result != SD_CLOSE_ABSENT && result != SD_CLOSE_RO) || !g_close.ops.verify(ctx, result)){
            close_finish_failure(0);
            break;
        }
        if(pw_elapsed() >= POWER_SYNC_MS){ close_finish_failure(1); break; }
        if(g_close.restart && !g_close.result){
            g_close.result = result;   /* give the lit screen a pass before the reboot syscall */
            g_close.ops.leaving(ctx, 1);
            break;
        }
        g_close.result = result;
        if(g_close.ops.terminal(ctx, g_close.restart) == 0){
            g_pw.phase = PW_HANDOFF; g_pw.t0 = g_pw.ops.now_ms(ctx); g_pw.bad = 0;
            if(!g_close.restart) g_close.ops.leaving(ctx, 0);
        } else if(result == SD_CLOSE_RO && !g_pw.keep_closed && g_close.ops.start(ctx, 1) == 0){
            g_close.result = 0; g_close.restore = 1; g_pw.t0 = g_pw.ops.now_ms(ctx);
        } else close_finish_failure(0);
        break;
    }
    case PW_HANDOFF:
        /* The card is closed and the player powers off within about 2 s. Card or USB trouble takes that back at once;
         * a player that is not seen only when it lasts. */
        if(valid == 1) g_pw.bad = 0;
        else if(!g_pw.bad){ g_pw.bad = 1; g_pw.bad_t0 = g_pw.ops.now_ms(ctx); }
        if(!valid || pw_elapsed() >= POWER_HANDOFF_MS ||
           (g_pw.bad && g_pw.ops.now_ms(ctx) - g_pw.bad_t0 >= POWER_HANDOFF_BAD_MS)){
            g_pw.cancel_sent = g_close.restart || g_pw.ops.send(ctx, "0806000C0000") == 0;
            g_pw.t0 = g_pw.ops.now_ms(ctx);
            g_pw.phase = PW_PROTECTED;
            close_release_mount();
            close_notice(g_pw.keep_closed ? "SD access paused. Connect power." :
                         "Shutdown didn't complete. Power-cycle the Disc.\nSD access paused.");
        }
        break;
    case PW_PROTECTED:
        if(!g_pw.cancel_sent && pw_elapsed() >= POWER_CANCEL_RETRY_MS){
            g_pw.cancel_sent = g_pw.ops.send(ctx, "0806000C0000") == 0;
            g_pw.t0 = g_pw.ops.now_ms(ctx);
        }
        break;
    default: break;
    }
    return g_pw.phase;
}

static void pw_fail(const char *msg){
    if(g_pw.announced){
        /* The player is powering off on its own and nothing can stop it: never reopen the card, send no cancel (there is none
         * to send). The card stays closed until the player restarts or the Disc goes down. */
        g_pw.cancel_sent = 1;
        g_pw.phase = PW_PROTECTED; g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        if(g_pw.ops.quiesce_end == close_no_reopen)
            close_notice("SD access paused.");
        return;
    }
    if(g_pw.phase == PW_HANDOFF){
        /* Take the player's timer back. 0806 does not persist and has no read-back, and a queued frame proves nothing, so
         * the cancel can never be confirmed: keep the card CLOSED (a stock power-off may still be pending) until the player
         * has restarted or the Disc reboots. */
        g_pw.cancel_sent = g_pw.ops.send(g_pw.ops.ctx, "0806000C0000") == 0;
        g_pw.phase = PW_PROTECTED; g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        g_pw.ops.toast(g_pw.ops.ctx, "Shutdown didn't complete - restart the Disc to use the card");
        return;
    }
    if(g_pw.keep_closed){
        /* Empty battery: do not admit fresh card writes after a failed drain/flush. No timer was sent. Audio may still
         * be playing, so the user may pause it (ops.failed); play stays refused. */
        if(g_pw.ops.failed) g_pw.ops.failed(g_pw.ops.ctx);
        g_pw.cancel_sent = 1;
        g_pw.phase = PW_PROTECTED; g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        g_pw.ops.toast(g_pw.ops.ctx, "Shutdown didn't complete - restart the Disc to use the card");
        return;
    }
    if(g_chg.st == PW_CHG_CARD_OPEN) g_pw.ops.quiesce_end(g_pw.ops.ctx);   /* charge-off mode keeps holding the card */
    g_pw.phase = PW_OFF;
    power_idle_reset();
    g_pw.ops.toast(g_pw.ops.ctx, msg);
}
int power_shutdown_begin(const power_ops_t *o){
    if(g_pw.phase != PW_OFF) return -1;
    if(!o || !o->quiesce_begin || !o->drained || !o->quiesce_end || !o->sync_start || !o->sync_poll || !o->sync_kill ||
       !o->send || !o->now_ms || !o->toast) return -1;
    g_pw.ops = *o; g_pw.announced = 0; g_pw.cancel_sent = 0; g_pw.keep_closed = 0;
    g_pw.ops.quiesce_begin(g_pw.ops.ctx);
    g_pw.phase = PW_DRAIN;
    g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
    g_pw.ops.toast(g_pw.ops.ctx, "Shutting down...");
    return 0;
}
pw_phase_t power_shutdown_phase(void){ return g_pw.phase; }
int power_close_polling(void){ return g_close.retired || (g_close.active && g_pw.phase != PW_PROTECTED); }
void power_shutdown_new_generation(void){
    /* the player restarted: charge-off mode ended with it, so its hold on the card ends too */
    pw_chg_card_t chg = g_chg.st;
    if(chg == PW_CHG_CARD_SYNC) g_chg.ops.sync_kill(g_chg.ops.ctx);
    g_chg.st = PW_CHG_CARD_OPEN;
    if(g_close.active) return;  /* the checked close owns its recovery */
    if(g_pw.phase != PW_PROTECTED &&
       !(g_pw.announced && g_pw.phase != PW_OFF)){
        if(chg != PW_CHG_CARD_OPEN && g_pw.phase == PW_OFF) g_chg.ops.quiesce_end(g_chg.ops.ctx);   /* a requested shutdown still running keeps it */
        return;
    }
    if(g_pw.phase == PW_SYNC)
        g_pw.ops.sync_kill(g_pw.ops.ctx);
    if(g_pw.ops.quiesce_end == close_no_reopen)
        close_notice("SD access paused.");
    g_pw.ops.quiesce_end(g_pw.ops.ctx);
    g_pw.phase = PW_OFF;
    g_pw.announced = 0;
    g_pw.cancel_sent = 0;
    power_idle_reset();
}
int power_shutdown_announced(const power_ops_t *o, unsigned gen){
    if(g_ann_set && g_ann_gen == gen) return 0;      /* once per player generation */
    if(g_close.active){
        if(g_pw.phase == PW_SYNC && !g_close.result) close_stop_worker();
        g_close.active = 0; g_close.recover = 0;
        if(!g_close.retired) close_release_mount();
        /* The stock path may flush, but cannot put the requested close back in service. */
        if(g_pw.phase != PW_HANDOFF){
            g_pw.phase = PW_DRAIN; g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        }
        g_pw.ops = *o;
        g_pw.ops.quiesce_end = close_no_reopen;
    }
    if(g_pw.phase != PW_OFF){
        /* a shutdown is already running (or has failed closed): join it, never start a second one */
        g_ann_gen = gen; g_ann_set = 1;
        g_pw.announced = 1;
        if(g_pw.phase == PW_PROTECTED) g_pw.cancel_sent = 1;   /* the player is powering off for real: stop retrying the cancel */
        if(g_pw.ops.end_beams) g_pw.ops.end_beams(g_pw.ops.ctx);
        return 0;
    }
    if(power_shutdown_begin(o) != 0) return -1;     /* quiesce_begin has run: admission is closed before anything else */
    g_ann_gen = gen; g_ann_set = 1;
    g_pw.announced = 1;
    if(g_pw.ops.end_beams) g_pw.ops.end_beams(g_pw.ops.ctx);
    return 1;
}
pw_phase_t power_shutdown_tick(void){
    if(g_close.active || g_close.retired){
        close_tick();
        if(g_close.active) return g_pw.phase;
    }
    switch(g_pw.phase){
    case PW_OFF: break;
    case PW_DRAIN:
        if(g_pw.ops.drained(g_pw.ops.ctx) || (g_pw.announced && pw_elapsed() >= POWER_ANNOUNCE_DRAIN_MS)){
            if(g_pw.ops.sync_start(g_pw.ops.ctx) != 0){ pw_fail("Couldn't shut down - try again"); break; }
            g_pw.phase = PW_SYNC; g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        } else if(pw_elapsed() >= POWER_DRAIN_MS) pw_fail("Couldn't shut down - card busy, it reopens when free");
        break;
    case PW_SYNC: {
        int r = g_pw.ops.sync_poll(g_pw.ops.ctx);
        if(r < 0){ pw_fail("Couldn't shut down - card flush failed"); break; }
        if(r == 1 && g_pw.announced){   /* the player already powers off: no 0806, just wait for it (a failure keeps the card closed) */
            g_pw.phase = PW_HANDOFF; g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        } else if(r == 1){
            /* 0806 is the stock sleep timer: 1 s should make the player run its own power-off routine within about 2 s.
             * UNVERIFIED: the player resets that counter every second while a separate state word equals 1
             * (mq_player_257.dis 0x4f4558-0x4f4560, 0x4f46a4); its meaning is not identified. The hand-off timeout below
             * covers it. */
            if(g_pw.ops.send(g_pw.ops.ctx, "0806000C0001") != 0){ pw_fail("Couldn't shut down - try again"); break; }
            g_pw.phase = PW_HANDOFF; g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        } else if(pw_elapsed() >= POWER_SYNC_MS){ g_pw.ops.sync_kill(g_pw.ops.ctx); pw_fail("Couldn't shut down - card busy, try again"); }
        break; }
    case PW_PROTECTED:
        if(!g_pw.cancel_sent && pw_elapsed() >= POWER_CANCEL_RETRY_MS){   /* keep trying to queue the cancel; never reopens */
            g_pw.cancel_sent = g_pw.ops.send(g_pw.ops.ctx, "0806000C0000") == 0;
            g_pw.t0 = g_pw.ops.now_ms(g_pw.ops.ctx);
        }
        break;
    case PW_HANDOFF:
        if(pw_elapsed() >= POWER_HANDOFF_MS) pw_fail("Couldn't shut down - try again");   /* still running: the player did not power off */
        break;
    }
    return g_pw.phase;
}

/* ---- power-key hold: charge-off mode and the lit power-key shutdown (power.h) ---- */
int power_chargeoff_step(pw_chargeoff_t *s, unsigned n, unsigned gen, int supported){
    int r = PW_CHG_NONE;
    if(s->have && gen != s->gen){ if(s->active) r = PW_CHG_LEAVE; s->active = 0; s->seen = 0; }   /* the player restarted */
    if(!s->have || gen != s->gen){ s->have = 1; s->gen = gen; s->seen = 0; }
    if(n == s->seen) return r;
    s->seen = n;
    if(n && !s->active && supported){ s->active = 1; return PW_CHG_ENTER; }   /* a LEAVE in the same call is superseded */
    return r;
}
static uint32_t chg_elapsed(void){ return g_chg.ops.now_ms(g_chg.ops.ctx) - g_chg.t0; }
int power_chargeoff_card_begin(const power_ops_t *o){
    if(g_chg.st != PW_CHG_CARD_OPEN) return -1;   /* already held */
    if(!o || !o->quiesce_begin || !o->drained || !o->quiesce_end || !o->sync_start || !o->sync_poll || !o->sync_kill ||
       !o->now_ms) return -1;
    g_chg.ops = *o;
    /* Admission closed first. A running shutdown has closed it already; the hold is still taken, so that shutdown's
     * failure (pw_fail) cannot reopen the card under the charge-off dialog. */
    if(g_pw.phase == PW_OFF) g_chg.ops.quiesce_begin(g_chg.ops.ctx);
    g_chg.st = PW_CHG_CARD_DRAIN; g_chg.t0 = g_chg.ops.now_ms(g_chg.ops.ctx);
    return 0;
}
pw_chg_card_t power_chargeoff_card_tick(void){
    switch(g_chg.st){
    case PW_CHG_CARD_DRAIN:
        if(g_chg.ops.drained(g_chg.ops.ctx)){   /* no deadline here: a writer still running would dirty the card after the flush */
            if(g_chg.ops.sync_start(g_chg.ops.ctx) != 0){ g_chg.st = PW_CHG_CARD_CLOSED; break; }   /* no flush: still closed */
            g_chg.st = PW_CHG_CARD_SYNC; g_chg.t0 = g_chg.ops.now_ms(g_chg.ops.ctx);
        }
        break;
    case PW_CHG_CARD_SYNC: {
        int r = g_chg.ops.sync_poll(g_chg.ops.ctx);
        if(r != 0) g_chg.st = PW_CHG_CARD_CLOSED;   /* flushed, or failed: either way the card stays closed */
        else if(chg_elapsed() >= POWER_SYNC_MS){ g_chg.ops.sync_kill(g_chg.ops.ctx); g_chg.st = PW_CHG_CARD_CLOSED; }
        break; }
    default: break;
    }
    return g_chg.st;
}
pw_chg_card_t power_chargeoff_card_state(void){ return g_chg.st; }
static int g_shutdown_wake;
int power_take_shutdown_wake(void){ int r = g_shutdown_wake; g_shutdown_wake = 0; return r; }

#ifndef POWER_CORE_ONLY
#include "screens.h"
#include "config.h"
#include "fwcaps.h"
#include "ipc.h"
#include "musicdb.h"
#include "art.h"
#include "scanner.h"
#include "shutdown_anim.h"
#include "system.h"
#include "modes.h"
#include "ui_dialog.h"
#include "theme_kit.h"
#include "i18n.h"
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#include <sys/reboot.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <dirent.h>
#include <glob.h>
#include <errno.h>
#include "lvgl/src/indev/lv_indev_private.h"   /* lv_indev_t.pointer.act_obj: the widget a held press belongs to */
#include "lvgl/src/widgets/slider/lv_slider_private.h"
#include "lvgl/src/indev/lv_indev_scroll.h"

void ui_sd_quiesce_begin(void); int ui_sd_quiesce_drained(void); void ui_sd_quiesce_end(void); void ui_power_beams_end(void);   /* main.c */
void ui_power_playback_closed(void);   /* main.c: queued beam starts and Return to Disc dropped, then ui_power_beams_end */

#define POWER_SYSCONFIG "/usr/data/fiio/db/sysconfig.db"

/* V2.73 on: 0664/0806/0808 SAME (IPC.md:96); the player still announces its power-off as aa03 0000 (IPC.md:102). */
int power_supported(void){ int v = fw_os_ver(); return v == 257 || v == 273; }
int power_apply_charge(int on){ return power_supported() ? power_apply_charge_via(ipc_send_cmd, on) : -1; }
int power_charging(long *current_now, int *report){
    int r = ipc_charge_snapshot(NULL);
    long cur = POWER_CURRENT_UNREADABLE;
    FILE *f = fopen("/sys/class/power_supply/cw221X-bat/current_now", "r");
    if(f){ if(fscanf(f, "%ld", &cur) != 1) cur = POWER_CURRENT_UNREADABLE; fclose(f); }
    if(current_now) *current_now = cur;
    if(report) *report = r;
    return power_charging_decide(r, cur);
}

static uint32_t g_key_ms; static int g_have_key;   /* physical-key input the main loop's touch timestamp misses */
static pw_take_t g_take; static int g_take_ok; static unsigned g_take_gen; static int g_take_gen_set;
static int take_read(void){ return power_read_sysconfig(POWER_SYSCONFIG, "POWER_SAVE"); }
/* diskOS owns idle power-off (see power.h): the player's own must be off, CONFIRMED by a POWER_SAVE re-read, before
 * diskOS's idle timer may run. Retried by power_tick until confirmed, and redone after every player reconnect (new ipc
 * generation). Stock's value is only recorded (cfg stock_power_save, for a restore); it never becomes the diskOS setting. */
static void take_generation(unsigned gen){
    if(!g_take_gen_set || gen != g_take_gen){
        g_take_gen = gen; g_take_gen_set = 1; power_takeover_reset(&g_take); g_take_ok = 0;
        power_idle_reset();
    }
}
static int take_send(const char *frame){ return ipc_send_automatic(frame, g_take_gen); }
static void idle_takeover(void){
    unsigned gen; int confirmed = ipc_confirmed_snapshot(&gen);
    take_generation(gen);
    if(!confirmed) return;
    if(g_take_ok) return;
    int sps = cfg_get_int("stock_power_save", 0), was = sps;
    int r = power_takeover_step(&g_take, take_read, take_send, &sps);
    if(sps != was) cfg_set_int("stock_power_save", sps);
    if(r == 1){ g_take_ok = 1; power_idle_reset(); }
}
static int idle_request(void){
    /* A USB session may have started since the periodic observation. */
    int mode = ui_detect_source_mode();
    if(mode == 1 || mode == 3) return -1;

    /* Decide against one snapshot of the player whose idle timer expired. */
    if(!ipc_idle_shutdown_allowed(g_take_gen, power_key_ui_supported()))
        return -1;

    return power_shutdown_request();
}
void power_note_input(void){ g_key_ms = lv_tick_get(); g_have_key = 1; }
void power_startup_mirror(void){
    if(cfg_get_int("gapless", -1) < 0){   /* adopt stock once; never replace a saved diskOS choice */
        int gap = power_read_sysconfig(POWER_SYSCONFIG, "PLAY_GAP");
        if(gap == 0 || gap == 1) cfg_set_int("gapless", gap);
    }
    if(!power_supported()) return;
    idle_takeover();
    int c = power_read_sysconfig(POWER_SYSCONFIG, "CHARGE_PROTECT");
    if(c >= 0){ c = c ? 1 : 0; if(c != cfg_get_int("charge_protect", 0)) cfg_set_int("charge_protect", c); }
}

static pid_t g_sync_pid;
/* Resume Playback: what the stock UI saves on its power-off screen. pos_seq > path_seq: the place belongs to this song. */
static void resume_place_save(void){
    track_state_t st; ipc_get_state(&st);
    if(st.have_track && st.pos_seq > st.path_seq) mdb_resume_place_save(st.path, st.position_ms);
}
static void real_quiesce_begin(void *c){
    (void)c;
    settings_shutdown_prompt_dismiss();   /* every accepted shutdown owns the screen: no Settings confirmation left behind */
    if(g_chg.st != PW_CHG_CARD_OPEN) return;   /* charge-off mode already holds the card: one shared acquisition */
    resume_place_save();
    ui_sd_quiesce_begin(); scanner_abort(); art_kill_all();
}
static int  real_drained(void *c){ (void)c; return ui_sd_quiesce_drained(); }
static void real_quiesce_end(void *c){ (void)c; ui_sd_quiesce_end(); }
static int  real_sync_start(void *c){
    (void)c;
    if(g_sync_pid > 0) return -1;
    pid_t p = fork();
    if(p < 0) return -1;
    if(p == 0){ setsid(); execlp("sync", "sync", (char *)NULL); _exit(127); }
    g_sync_pid = p; return 0;
}
static int  real_sync_poll(void *c){
    (void)c;
    if(g_sync_pid <= 0) return -1;
    int st = 0;
    pid_t w = waitpid(g_sync_pid, &st, WNOHANG);
    if(w == 0 || (w < 0 && errno == EINTR)) return 0;
    if(w < 0){ if(errno == ECHILD) g_sync_pid = 0; return -1; }
    g_sync_pid = 0;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 1 : -1;
}
static void real_sync_kill(void *c){
    if(g_sync_pid <= 0) return;
    kill(-g_sync_pid, SIGKILL); kill(g_sync_pid, SIGKILL);
    (void)real_sync_poll(c);
}
static int  real_send(void *c, const char *f){ (void)c; return ipc_send_cmd(f); }
static uint32_t real_now(void *c){ (void)c; return lv_tick_get(); }
static int g_restart_notice_pending;
static const char g_restart_notice[]=
    "Shutdown didn't complete - restart the Disc to use the card";

static void real_toast(void *c, const char *m){
    (void)c;
    if(!strcmp(m,g_restart_notice)){
        g_restart_notice_pending=!ui_screen_backlight_on();
        if(g_restart_notice_pending) return;
    }
    ui_toast(m);
}
static void real_end_beams(void *c){ (void)c; ui_power_beams_end(); }

/* The closing animation (shutdown_anim.c) only observes: it starts after the SD-safe sequence has begun, and is then fed the
 * phase by the main loop. Nothing in the sequence above waits for it, reorders around it or reads it. */
int power_shutdown_request_with(const power_ops_t *o, int screen_lit){
    int r = power_shutdown_begin(o);
    if(r == 0) shutdown_anim_start(screen_lit);   /* a dark panel gets no animation and is never woken for one */
    return r;
}

/* Battery shutdown alone adds a playback drain; the power-key announcement path is unchanged. */
int power_battery_shutdown_with(const power_ops_t *o, int screen_lit){
    int r = power_shutdown_request_with(o, screen_lit);
    if(r == 0){
        g_pw.keep_closed = 1;
        if(o->end_beams) o->end_beams(o->ctx);
    }
    return r;
}
static void battery_quiesce(void *c){
    real_quiesce_begin(c);
    ipc_battery_stop_begin();
}
static int battery_drained(void *c){
    return ipc_battery_stop_poll() && ui_cast_phase() == 0 && real_drained(c);
}
static void battery_quiesce_end(void *c){
    ipc_battery_stop_end();
    real_quiesce_end(c);
}
static void battery_failed(void *c){ (void)c; ipc_battery_stop_fail(); }
/* The proven stop must still hold at every sync poll, right up to the one that lets the core send 0806: a failed hold
 * is a failed step (pw_fail keep_closed: PW_PROTECTED, battery_failed, no 0806). While the stop is younger than the
 * settle delay the sync result is not read, so 0806 waits; the sync keeps running. */
#ifdef DISKOS_HOST
static int battery_sync_poll(void *c){
    if(g_pw.announced) return real_sync_poll(c);   /* the player is powering off on its own: nothing to hold, just flush */
    int held = ipc_battery_stop_holds();
    if(held < 0){ (void)real_sync_poll(c); return -1; }   /* reap a finished flush; a running one is left alone */
    if(held == 0) return 0;
    return real_sync_poll(c);
}
#endif
#ifndef DISKOS_HOST
static struct {
    sd_close_mount_t mount;
    int have_mount, worker_uncertain, mount_fd;
    long player;
    unsigned long long player_start;
    unsigned generation;
    pid_t worker;
} g_real_close = { .mount_fd = -1 };
static void checked_release_mount(void *ctx){
    (void)ctx;
    if(g_real_close.mount_fd >= 0) close(g_real_close.mount_fd);
    g_real_close.mount_fd = -1;
    g_real_close.have_mount = 0;
}
static const char *g_close_pending;

static void checked_toast(void *ctx, const char *msg){
    (void)ctx;
    /* Keep the English key through the check and any deferral. ui_toast() translates when it renders. */
    int lit = ui_screen_backlight_on();
    if(!strcmp(msg, "Closing SD card...") || !strcmp(msg, "Restarting...")){
        if(lit) ui_toast(msg);
        return;
    }
    g_close_pending = lit ? NULL : msg;
    if(lit) ui_toast(msg);
}
void power_close_show_pending(void){
    static int checked;
    if(!checked){
        checked = 1;
        if(!g_close.active && sd_close_hold_present()) checked_toast(NULL, "SD access paused.");
    }
    if(g_close_pending && ui_screen_backlight_on()){
        ui_toast(g_close_pending);
        g_close_pending = NULL;
    }
}
static int checked_same_player(void){
    long pid;
    unsigned long long start;
    return ui_sd_close_player(&pid, &start) &&
           pid == g_real_close.player && start == g_real_close.player_start;
}
static int checked_owner(void){
    return !ui_sd_close_usb_busy() && ui_sd_close_mount_idle() && checked_same_player();
}
/* Idle evidence for a player that never answers (ipc.c "battery shutdown"): every playback PCM substream is closed,
 * and the bound player (same pid and start time, checked before and after) has no descriptor and no mapping on the
 * card's mount. Anything unreadable is not idle. Device facts: after a fresh V2.57 boot with nothing played the player
 * held no card descriptor and every PCM substream read "closed" (scratch/device-runs/s2-130-step3b.txt). */
static int checked_pcm_closed(void){
    glob_t paths = {0};
    if(glob("/proc/asound/card*/pcm*p/sub*/status", GLOB_ERR, NULL, &paths) != 0){ globfree(&paths); return 0; }
    int ok = paths.gl_pathc > 0;
    for(size_t i = 0; ok && i < paths.gl_pathc; i++){
        char buf[64];
        int fd = open(paths.gl_pathv[i], O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        ssize_t n = fd >= 0 ? read(fd, buf, sizeof buf - 1) : -1;
        if(fd >= 0) close(fd);
        ok = n == 7 && !memcmp(buf, "closed\n", 7);   /* the kernel's whole text for a closed substream */
    }
    globfree(&paths);
    return ok;
}
static int checked_player_off_card(void){
    if(!g_real_close.have_mount) return 0;
    if(!g_real_close.mount.id) return 1;                       /* no card mounted: nothing can be open on it */
    dev_t card = makedev(g_real_close.mount.major, g_real_close.mount.minor);
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/fd", g_real_close.player);
    DIR *d = opendir(path);
    if(!d) return 0;
    int ok = 1;
    while(ok){
        errno = 0;
        struct dirent *e = readdir(d);
        if(!e){ ok = errno == 0; break; }                      /* a read error is not the end of the list */
        if(e->d_name[0] == '.') continue;
        struct stat st;
        if(fstatat(dirfd(d), e->d_name, &st, 0) != 0){ ok = errno == ENOENT; continue; }   /* closed meanwhile */
        if(st.st_dev == card) ok = 0;
    }
    closedir(d);
    if(!ok) return 0;
    snprintf(path, sizeof path, "/proc/%ld/maps", g_real_close.player);
    FILE *f = fopen(path, "re");
    if(!f) return 0;
    char line[512];
    while(ok && fgets(line, sizeof line, f)){
        unsigned ma, mi;
        if(sscanf(line, "%*s %*s %*s %x:%x", &ma, &mi) != 2 || makedev(ma, mi) == card) ok = 0;   /* malformed: not idle */
        while(!strchr(line, '\n') && fgets(line, sizeof line, f)) ;   /* skip the rest of a long path */
    }
    if(ferror(f)) ok = 0;
    fclose(f);
    return ok;
}
static int checked_player_idle(void){
    return checked_same_player() && checked_pcm_closed() && checked_player_off_card() && checked_same_player();
}
/* The sound comes from outside and the player has nothing open on the card: closing the card needs no stop report.
 * checked_reserve already matched Bluetooth and AirPlay to the player's own mode; USB DAC is read from its gadget, which
 * also survives a UI restart. */
static int checked_outside(void){
    int source = ui_get_source_mode();
    if(source < 0 || (source != 2 && source != SOURCE_AIRPLAY && ui_detect_source_mode() != 1)) return 0;
    return checked_same_player() && checked_player_off_card() && checked_same_player();
}
/* At most every 200 ms unless forced; ipc.c treats evidence older than BATTERY_STOP_IDLE_FRESH_MS as none, and the
 * commit of an idle stop needs a sample taken right before it (forced from checked_terminal). */
static void checked_idle_sample(int force){
    static uint32_t at;
    static int have;
    uint32_t now = real_now(NULL);
    if(!force && have && now - at < 200u) return;
    have = 1; at = now;
    ipc_battery_stop_idle_evidence(checked_player_idle());
    ipc_battery_stop_outside_evidence(checked_outside());
}
static void checked_idle_refresh(void){ checked_idle_sample(0); }
static pw_close_start_t checked_reserve(void *ctx){
    (void)ctx;
    if(sd_close_hold_present()) return PW_CLOSE_HELD;
    if(ui_sd_close_usb_busy()) return PW_CLOSE_USB;
    if(ui_source_switch_pending() || modes_output_busy()) return PW_CLOSE_BUSY;
    if(power_chargeoff_active() || g_real_close.mount_fd >= 0) return PW_CLOSE_BUSY;
    g_real_close.generation = ipc_generation();
    int source = ui_get_source_mode();
    if(source == 2 || source == SOURCE_AIRPLAY){
        ipc_source_evidence e;
        ipc_source_snapshot(&e);
        if(!e.valid || e.generation != g_real_close.generation || e.mode != (source == 2 ? 6 : 10))
            return PW_CLOSE_LOCAL;
    }
    if(!ipc_sd_close_valid(g_real_close.generation) ||
       !ui_sd_close_player(&g_real_close.player, &g_real_close.player_start)) return PW_CLOSE_BUSY;
    g_real_close.have_mount = 0;
    g_real_close.worker_uncertain = 0;
    return ui_sd_close_reserve_mount();
}
static void checked_quiesce(void *ctx){
    ipc_sd_close_hold(1);
    battery_quiesce(ctx);
}
static void checked_end(void *ctx){
    battery_quiesce_end(ctx);
    ipc_sd_close_hold(0);
}
static void checked_beams(void *ctx){
    (void)ctx;
    void ui_power_playback_closed(void);
    ui_power_playback_closed();
}
static int checked_drained(void *ctx){
    if(!ui_sd_close_mount_idle()) return 0;
    if(!g_real_close.have_mount){
        if(!checked_owner() || !sd_close_capture(&g_real_close.mount, &g_real_close.mount_fd)) return -1;
        g_real_close.have_mount = 1;
    }
    checked_idle_refresh();
    if(!battery_drained(ctx) || ipc_battery_stop_holds() != 1)
        return real_drained(ctx) && ui_cast_phase() == 0 ? -2 : 0;
    return 1;
}
static int checked_valid(void *ctx){
    (void)ctx;
    if(g_real_close.have_mount) checked_idle_refresh();   /* keeps the idle evidence fresh through sync and commit */
    if(ipc_poweroff_announced(NULL)) return -1;
    if(!ipc_sd_close_valid(g_real_close.generation) || ui_sd_close_usb_busy()) return 0;
    if(g_pw.phase != PW_HANDOFF || g_close.restart) return 1;
    if(!ui_sd_close_mount_idle() || !sd_close_verify(&g_real_close.mount, g_real_close.mount_fd, g_close.result)) return 0;
    return checked_same_player() ? 1 : 2;
}
static int checked_start(void *ctx, int restore){
    if(!g_real_close.have_mount || !checked_owner() || checked_valid(ctx) != 1) return -1;
    if(restore && (g_real_close.mount.ro ||
                   !sd_close_verify(&g_real_close.mount, g_real_close.mount_fd, SD_CLOSE_RO))) return -1;
    g_real_close.worker = sd_close_worker_start(&g_real_close.mount, g_real_close.mount_fd, restore);
    return g_real_close.worker > 0 ? 0 : -1;
}
static int checked_poll(void *ctx){
    (void)ctx;
    if(g_real_close.worker <= 0) return SD_CLOSE_ERROR;
    int status;
    pid_t r = waitpid(g_real_close.worker, &status, WNOHANG);
    if(r == 0 || (r < 0 && errno != ECHILD)) return 0;
    g_real_close.worker = 0;
    if(r < 0){ g_real_close.worker_uncertain = 1; return SD_CLOSE_ERROR; }
    if(!WIFEXITED(status)) return SD_CLOSE_ERROR;
    int code = WEXITSTATUS(status);
    return code >= SD_CLOSE_ABSENT && code <= SD_CLOSE_RW ? code : SD_CLOSE_ERROR;
}
static void checked_cancel(void *ctx){
    (void)ctx;
    if(g_real_close.worker > 0) kill(g_real_close.worker, SIGKILL);
}
static int checked_verify(void *ctx, int result){
    return checked_owner() && checked_valid(ctx) == 1 && ipc_battery_stop_holds() == 1 &&
           sd_close_verify(&g_real_close.mount, g_real_close.mount_fd, result);
}
/* Restart only. The stock player creates POWER_RESUME_FLAG when it resumes at boot and removes it in its own power-off
 * routine; a Restart reboots without that routine, so the next boot would read the flag as a crash and drop the resume
 * row. Removed once the restart is committed, and made durable with a directory fsync (/usr/data is UBIFS; reboot(2)
 * does not flush it). Runs under the ipc locks: one unlink and one fsync of a single directory, no sync(). A missing
 * file is normal and any failure is ignored: the restart goes on. */
static void restart_clear_resume_flag(void){
    if(unlink(POWER_RESUME_FLAG) != 0) return;
    int fd = open(POWER_RESUME_DIR, O_RDONLY | O_DIRECTORY);
    if(fd < 0) return;
    (void)fsync(fd);
    close(fd);
}
static int checked_reboot(void){ restart_clear_resume_flag(); reboot(RB_AUTOBOOT); return -1; }
static int checked_commit_ready(void){
    return checked_owner() && sd_close_verify(&g_real_close.mount, g_real_close.mount_fd, g_close.result) &&
           pw_elapsed() < POWER_SYNC_MS;
}
static int checked_terminal(void *ctx, int restart){
    if(checked_valid(ctx) != 1) return -1;
    checked_idle_sample(1);   /* outside the ipc locks; ipc_sd_close_commit wants it fresh for an idle stop */
    return ipc_sd_close_commit(g_real_close.generation,
                               restart ? checked_reboot : NULL, checked_commit_ready);
}
static int checked_cancel_timer(void *ctx, const char *frame){
    (void)ctx; (void)frame;
    if(!checked_same_player()) return -1;
    return ipc_sd_close_cancel(g_real_close.generation);
}
static int checked_reopen(void *ctx){
    (void)ctx;
    return !g_real_close.worker_uncertain && g_real_close.have_mount && !g_real_close.mount.ro &&
           sd_io_healthy() && checked_owner() &&
           sd_close_verify(&g_real_close.mount, g_real_close.mount_fd, SD_CLOSE_RW) && !ipc_poweroff_announced(NULL) &&
           !ipc_chargeoff_announced(NULL) && sd_close_hold_drop();
}
static void checked_leaving(void *ctx, int restart){
    if(restart) checked_toast(ctx, "Restarting...");
    else shutdown_anim_start(ui_screen_backlight_on());
}
static int checked_request(int restart, int battery){
    if(power_shutdown_phase() == PW_PROTECTED){ checked_toast(NULL, "SD access paused."); return -1; }
    /* Announcements still use the ordinary drain and sync, with this request's hold retained. */
    const power_close_ops_t ops = {
        .base = {
            .quiesce_begin = checked_quiesce, .drained = checked_drained, .quiesce_end = checked_end,
            .send = checked_cancel_timer, .now_ms = real_now, .toast = checked_toast,
            .end_beams = checked_beams, .failed = battery_failed,
        },
        .reserve = checked_reserve, .valid = checked_valid, .start = checked_start, .poll = checked_poll,
        .cancel = checked_cancel, .verify = checked_verify, .terminal = checked_terminal,
        .reopen = checked_reopen, .leaving = checked_leaving, .release = checked_release_mount,
    };
    int r = power_close_begin(&ops, restart, battery);
    if(r == 0 && restart) ui_rtc_save_now();
    return r;
}
#else
void power_close_show_pending(void){}
#endif
int power_restart_request(void){
#ifndef DISKOS_HOST
    return checked_request(1, 0);
#else
    return -1;
#endif
}
int power_shutdown_request(void){
    if(!power_supported()){ ui_toast(tr("Not available on this firmware")); return -1; }
#ifndef DISKOS_HOST
    return checked_request(0, 0);
#else
    if(power_shutdown_phase() == PW_PROTECTED){ ui_toast(tr("Shutdown didn't complete - restart the Disc to use the card")); return -1; }
    power_ops_t o = { real_quiesce_begin, real_drained, real_quiesce_end, real_sync_start, real_sync_poll, real_sync_kill,
                      real_send, real_now, real_toast, NULL, real_end_beams };
    return power_shutdown_request_with(&o, ui_screen_backlight_on());
#endif
}
static int battery_supported(void){
    /* 0806 is mapped for these two versions; other battery notices need no backend. */
    int v = fw_os_ver();
    return v == 240 || v == 257 || v == 273;   /* V2.73: 0806 SAME (IPC.md:96) */
}
static int battery_request(void){
    /* 0806 callback: P240 table 0x82d2e0 -> 0x413910 -> 0x4e8628 (seconds at 0x82e9ac);
     * P257 table 0x838c40 -> 0x415100 -> 0x4f1800. Only battery shutdown extends to V2.40. */
    if(!battery_supported()) return -1;
#ifndef DISKOS_HOST
    return checked_request(0, 1);
#else
    power_ops_t o = { battery_quiesce, battery_drained, battery_quiesce_end, real_sync_start, battery_sync_poll, real_sync_kill,
                      real_send, real_now, real_toast, NULL, real_end_beams, battery_failed };
    return power_battery_shutdown_with(&o, ui_screen_backlight_on());
#endif
}

static pw_battery_t g_battery;
static ui_dialog_t g_battery_dialog;
static lv_obj_t *g_battery_body;
static int g_battery_seconds = -1;
static void battery_dialog_close(void){
    if(g_battery_dialog.scrim) lv_obj_delete(g_battery_dialog.scrim);
    memset(&g_battery_dialog, 0, sizeof g_battery_dialog);
    g_battery_body = NULL; g_battery_seconds = -1;
}
int power_battery_capacity(void){
    int capacity = -1; char buf[32], *end;
    FILE *f = fopen("/sys/class/power_supply/cw221X-bat/capacity", "r");
    if(!f) return -1;
    if(fgets(buf, sizeof buf, f)){
        long n = strtol(buf, &end, 10);
        if(end != buf && (*end == '\n' || *end == 0) && n >= 0 && n <= 100) capacity = (int)n;
    }
    fclose(f);
    return capacity;
}
static int battery_charging_now(void){
    long cur = POWER_CURRENT_UNREADABLE;
    int state = power_charging(&cur, NULL);
    return power_battery_charging_decide(state, cur);
}
static void battery_finish(int immediate){
    if(g_battery.counting && (immediate || power_battery_seconds(&g_battery, lv_tick_get()) == 0))
        power_battery_observe(power_battery_capacity(), battery_charging_now());
    if(power_battery_due(&g_battery, lv_tick_get(), immediate)){
        battery_dialog_close();
        if(battery_request() != 0){   /* retry after a new full countdown, never a fast request loop */
            g_battery.fired = 0; g_battery.counting = 1; g_battery.started = lv_tick_get();
        }
    }
}
static void battery_off_now(lv_event_t *e){
    (void)e;
    battery_finish(1);
}
void power_battery_observe(int capacity, int charging){
    if(power_shutdown_phase() != PW_OFF){ g_battery.counting = 0; battery_dialog_close(); return; }
    g_battery.fired = 0; /* a failed-closed shutdown recovered to PW_OFF; retain warning latches */
    int notice = power_battery_sample(&g_battery, lv_tick_get(), capacity, charging);
    if(!battery_supported()) g_battery.counting = 0;
    if(!g_battery.counting) battery_dialog_close();
    if(notice == PW_BAT_LOW10) ui_toast(tr("Battery low - 10%. Charge soon."));
    if(notice == PW_BAT_LOW5) ui_toast(tr("Battery low - 5%. Charge soon."));
    if(notice == PW_BAT_FULL) ui_toast(tr("Battery fully charged"));
}
void power_battery_tick(void){
    if(power_shutdown_phase()!=PW_PROTECTED)
        g_restart_notice_pending=0;
    else if(g_restart_notice_pending && ui_screen_backlight_on()){
        ui_toast(g_restart_notice);
        g_restart_notice_pending=0;
    }
    if(power_shutdown_phase() != PW_OFF){ g_battery.counting = 0; battery_dialog_close(); return; }
    if(!battery_supported()){ g_battery.counting = 0; battery_dialog_close(); return; }
    battery_finish(0);
    if(!g_battery.counting){ battery_dialog_close(); return; }
    if(!g_battery_dialog.scrim){
        ui_dialog_cfg_t cfg = { .width = 296, .margin = 4, .scrim = 1, .actions = 1, .fit_width = 1 };
        g_battery_dialog = ui_dialog_create(lv_layer_top(), &cfg);
        lv_obj_t *title = ui_dialog_label(&g_battery_dialog, tr("Battery empty"));
        lv_obj_set_style_text_font(title, TF(UI_16), 0);
        lv_obj_set_style_text_color(title, TC(TEXT_PRIMARY), 0);
        g_battery_body = ui_dialog_label(&g_battery_dialog, "");
        lv_obj_set_style_text_font(g_battery_body, TF(UI_14), 0);
        lv_obj_set_style_text_color(g_battery_body, theme_color(THEME_CLR_TEXT_MUTED), 0);
        ui_dialog_button(&g_battery_dialog, tr("Turn off now"), THEME_CLR_ACCENT_EMPHASIS, battery_off_now, "battery.off_now");
    }
    int secs = power_battery_seconds(&g_battery, lv_tick_get());
    if(secs != g_battery_seconds){
        char body[120];
        snprintf(body, sizeof body, tr("The Disc turns off in %d s to keep your music card safe."), secs);
        lv_label_set_text(g_battery_body, body);
        g_battery_seconds = secs;
        ui_dialog_finalize(&g_battery_dialog);
    }
}

/* Works on every firmware that sends aa03 (the 0806 hand-off is not used), so it is not gated on power_supported(). */
int power_shutdown_announced_with(const power_ops_t *o, int screen_lit, unsigned gen){
    int r = power_shutdown_announced(o, gen);
    if(r == 1) shutdown_anim_start(screen_lit);
    return r;
}
static unsigned g_power_poll_gen;   /* the player generation power_poll_player_poweroff last processed */
void power_poll_player_poweroff(void){
    static unsigned seen_gen, seen_n; static int have;
    unsigned gen, n = ipc_poweroff_announced(&gen);
    g_power_poll_gen = gen;
    if(have && gen != seen_gen) power_shutdown_new_generation();
    if(have && gen == seen_gen && n == seen_n) return;   /* nothing new */
    if(n == 0){ seen_gen = gen; seen_n = 0; have = 1; return; }
    power_ops_t o = { real_quiesce_begin, real_drained, real_quiesce_end, real_sync_start, real_sync_poll, real_sync_kill,
                      real_send, real_now, real_toast, NULL, real_end_beams };
    /* Stock always shows its power-off screen lit (the player lights its own LCD in 0x4e6f0c when it was off). A dark
     * diskOS panel is lit for the closing animation here, where diskOS did not ask for the power-off (power key, cable
     * out in charge-off mode); a sequence diskOS started (sleep timer, idle, battery) is only joined (r 0) and stays dark. */
    int lit = ui_screen_backlight_on(), wake = !lit && power_off_lit_supported();
    int r = power_shutdown_announced_with(&o, lit || wake, gen);
    if(r < 0) return;   /* incomplete ops: retry next pass */
    if(r == 1 && wake) g_shutdown_wake = 1;
    fprintf(stderr, "power: player power-off frame (aa03 0000) #%u gen %u: %s%s\n", n, gen,
            r == 1 ? "SD-safe close started" : "joined / already acted", r == 1 && wake ? ", panel lit for it" : "");
    seen_gen = gen; seen_n = n; have = 1;
}

/* V2.73: no charge-off mode, so no dialog. The key-hold branch is gone (P273@0x5269ac calls the power-off at 0x5261b0
 * directly); on USB power that routine ends in `reboot -f` (0x5264c8) and the stock charge screen runs before any UI. */
int power_key_ui_supported(void){ int v = fw_os_ver(); return v == 257 || (POWER_KEY_UI_ON_V240 && v == 240); }
/* V2.73 on: the power-off routine lights its own sleeping LCD after the aa03 0000 frame, then sleeps 3 s, as V2.57 does
 * (P273@0x5262fc-0x52633c, 0x526514-0x526568 = P257@0x4e6fd4-0x4e7004, 0x4e70b0-0x4e7104). */
int power_off_lit_supported(void){ return power_key_ui_supported() || fw_os_ver() == 273; }

/* Charge-off mode (power.h). The dialog sits on lv_layer_sys, above every top-layer overlay created later (volume, toasts,
 * the battery dialog, a keyboard), over a scrim that takes every touch (LVGL searches the system layer first;
 * screen_dialog_open()/screen_modal_open() report it so the edge gestures stop too). It has no buttons: stock offers no way
 * out but the cable or the key. The closing animation always draws above it (shutdown_anim_above_chargeoff). */
static pw_chargeoff_t g_chg_poll;
static ui_dialog_t g_chg_dialog;
static lv_obj_t *g_chg_title, *g_chg_pct;
static int g_chg_shown = -2;
static pid_t g_chg_sync_pid;   /* its own flush child: never the shutdown sequence's g_sync_pid */
int power_sd_children_pending(void){
    return g_close.retired || g_sync_pid > 0 || g_chg_sync_pid > 0;
}
static int  chg_sync_start(void *c){
    (void)c;
    if(g_chg_sync_pid > 0) return -1;   /* an earlier flush child is not collected yet */
    pid_t p = fork();
    if(p < 0) return -1;
    if(p == 0){ setsid(); execlp("sync", "sync", (char *)NULL); _exit(127); }
    g_chg_sync_pid = p; return 0;
}
/* The pid is kept until the child is collected, also after the card state has moved on (a killed child can take a while
 * to exit): power_chargeoff_poll keeps collecting it, so charge-off mode never leaves a zombie behind for hours. */
static int  chg_sync_poll(void *c){
    (void)c;
    if(g_chg_sync_pid <= 0) return -1;
    int st = 0;
    pid_t w = waitpid(g_chg_sync_pid, &st, WNOHANG);
    if(w == 0 || (w < 0 && errno == EINTR)) return 0;
    if(w < 0){ if(errno == ECHILD) g_chg_sync_pid = 0; return -1; }
    g_chg_sync_pid = 0;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 1 : -1;
}
static void chg_sync_kill(void *c){
    if(g_chg_sync_pid <= 0) return;
    kill(-g_chg_sync_pid, SIGKILL); kill(g_chg_sync_pid, SIGKILL);
    (void)chg_sync_poll(c);
}
int power_chargeoff_active(void){ return g_chg_dialog.scrim != NULL; }
static void chargeoff_hide(void){
    if(g_chg_dialog.scrim) lv_obj_delete(g_chg_dialog.scrim);
    memset(&g_chg_dialog, 0, sizeof g_chg_dialog);
    g_chg_title = g_chg_pct = NULL; g_chg_shown = -2;
}
/* Charge-off takes an existing contact through its release. Finish the old
 * control's drag without feeding it a new coordinate or committing a release. */
static void chargeoff_take_held_press(void){
    for(lv_indev_t *in = lv_indev_get_next(NULL); in; in = lv_indev_get_next(in)){
        if(lv_indev_get_type(in) != LV_INDEV_TYPE_POINTER ||
           lv_indev_get_state(in) != LV_INDEV_STATE_PRESSED) continue;

        if(lv_indev_get_scroll_obj(in)){
            /* Finish at the current position, including edge return or row snap. */
            in->pointer.scroll_throw_vect = (lv_point_t){0, 0};
            in->pointer.scroll_throw_vect_ori = (lv_point_t){0, 0};
            lv_indev_scroll_throw_handler(in);
        }

        lv_obj_t *held = in->pointer.act_obj;
        if(held && lv_obj_check_type(held, &lv_slider_class)){
            lv_slider_t *slider = (lv_slider_t *)held;
            slider->dragging = false;
            slider->value_to_set = NULL;
            lv_obj_add_flag(held, lv_obj_get_width(held) >= lv_obj_get_height(held)
                                  ? LV_OBJ_FLAG_SCROLL_CHAIN_VER
                                  : LV_OBJ_FLAG_SCROLL_CHAIN_HOR);
        }
        if(held && lv_obj_check_type(held, &lv_roller_class))
            lv_roller_set_selected(held, lv_roller_get_selected(held), LV_ANIM_OFF);

        lv_indev_reset(in, NULL);
        /* The old target is already detached. Swallow this contact through lift. */
        lv_indev_wait_release(in);
    }
}
void power_chargeoff_show(int capacity){
    if(!g_chg_dialog.scrim){
        chargeoff_take_held_press();
        settings_shutdown_prompt_dismiss();
        ui_dialog_cfg_t cfg = { .width = 296, .margin = 4, .scrim = 1, .actions = 0, .fit_width = 1 };
        g_chg_dialog = ui_dialog_create(lv_layer_sys(), &cfg);
        g_chg_title = ui_dialog_label(&g_chg_dialog, "");
        lv_obj_set_style_text_font(g_chg_title, TF(UI_16), 0);
        lv_obj_set_style_text_color(g_chg_title, TC(TEXT_PRIMARY), 0);
        g_chg_pct = ui_dialog_label(&g_chg_dialog, "");
        lv_obj_set_style_text_font(g_chg_pct, TF(UI_32), 0);
        lv_obj_set_style_text_color(g_chg_pct, theme_color(THEME_CLR_ACCENT_EMPHASIS), 0);
        lv_obj_t *b = ui_dialog_label(&g_chg_dialog, tr("Playback is off. Unplug the cable or hold the power key to turn the Disc off."));
        lv_obj_set_style_text_font(b, TF(UI_14), 0);
        lv_obj_set_style_text_color(b, theme_color(THEME_CLR_TEXT_MUTED), 0);
        g_chg_shown = -2;
        shutdown_anim_above_chargeoff();   /* a closing animation already running stays on top */
    }
    if(capacity < 0 && g_chg_shown != -2) return;   /* unreadable: keep what is shown */
    if(capacity > 100) capacity = 100;
    if(capacity == g_chg_shown) return;
    lv_label_set_text(g_chg_title, capacity >= 100 ? tr("Charged") : tr("Charging"));
    if(capacity >= 0){ char p[16]; snprintf(p, sizeof p, "%d%%", capacity); lv_label_set_text(g_chg_pct, p); }
    else lv_label_set_text(g_chg_pct, "--");
    g_chg_shown = capacity < 0 ? -1 : capacity;
    ui_dialog_finalize(&g_chg_dialog);
}
void power_chargeoff_observe(int capacity){ if(g_chg_dialog.scrim) power_chargeoff_show(capacity); }
int power_chargeoff_poll(void){
    if(g_chg_sync_pid > 0 && power_chargeoff_card_state() != PW_CHG_CARD_SYNC) (void)chg_sync_poll(NULL);   /* a retired flush child */
    unsigned gen, n = ipc_chargeoff_announced(&gen);
    /* The receiver may have moved to a new player generation between the two counter reads: wait until the power-off poll
     * has processed it (power_shutdown_new_generation), or its reopen would end a hold that belongs to the new player. The
     * counts persist, so the frame is consumed on the next pass. */
    if(gen != g_power_poll_gen) return PW_CHG_NONE;
    int act = power_chargeoff_step(&g_chg_poll, n, gen, power_key_ui_supported());
    if(act == PW_CHG_LEAVE){   /* the player restarted: the card is reopened by power_shutdown_new_generation */
        chargeoff_hide();
        power_set_hold(POWER_HOLD_CHARGEOFF, 0);
        fprintf(stderr, "power: charge-off mode ended (player restarted, gen %u)\n", gen);
    } else if(act == PW_CHG_ENTER){
        fprintf(stderr, "power: player charge-off frame (aa03 0002) #%u gen %u: dialog%s\n", n, gen,
                POWER_CHARGEOFF_CLOSES_CARD ? ", card closing" : "");
        power_set_hold(POWER_HOLD_CHARGEOFF, 1);   /* stock never idle-powers-off on USB power */
        ui_power_playback_closed();                /* playback is closed: no beam outlives it, no queued start revives it */
        power_chargeoff_show(power_battery_capacity());
        if(POWER_CHARGEOFF_CLOSES_CARD){
            power_ops_t o = { real_quiesce_begin, real_drained, real_quiesce_end, chg_sync_start, chg_sync_poll, chg_sync_kill,
                              real_send, real_now, real_toast, NULL, NULL };
            if(power_chargeoff_card_begin(&o) != 0) fprintf(stderr, "power: charge-off: card already held\n");
        }
    }
    if(power_chargeoff_card_state() == PW_CHG_CARD_DRAIN || power_chargeoff_card_state() == PW_CHG_CARD_SYNC)
        (void)power_chargeoff_card_tick();
    return act;
}

static int read_temp_tenths(int *out){
    FILE *f = fopen("/sys/class/power_supply/cw221X-bat/temp", "r");
    if(!f) return -1;
    int t = 0, ok = fscanf(f, "%d", &t) == 1;
    fclose(f);
    if(!ok) return -1;
    *out = t; return 0;
}
static uint32_t g_power_next;
uint32_t power_next_deadline(void){return g_power_next;}
void power_tick(uint32_t last_input_ms, int playing){
    static uint32_t last; static int have_last, temp_state;
    if(g_sync_pid > 0 && (g_pw.phase != PW_SYNC || g_close.active))
        (void)real_sync_poll(NULL);
    power_shutdown_tick();
    uint32_t now = lv_tick_get();
    int receiver_mode = ipc_player_mode();
    static uint32_t usb_last;
    static int usb_seen, observed_mode;
    if(!usb_seen || now - usb_last >= 1000u){
        usb_last = now; usb_seen = 1;
        observed_mode = ui_detect_source_mode();
    }
    int selected_mode = ui_get_source_mode();
    /* Observed USB storage export or a bound DAC holds even after a UI restart.
     * Also hold during a selected USB transition or a607 UAC (wire mode 1;
     * COMMAND_MAP.md). UI 2 / wire 6 and 10 are Bluetooth / AirPlay receiving.
     * These holds affect idle expiry only, never screen-off or Shut down. */
    power_set_hold(POWER_HOLD_RECEIVER, observed_mode == 1 || observed_mode == 3 ||
                   selected_mode == 1 || selected_mode == 3 || receiver_mode == 1 ||
                   ui_receiver_active() || selected_mode == 2 ||
                   receiver_mode == 6 || receiver_mode == 10);
    if(power_supported()){
        take_generation(ipc_generation()); /* invalidate ownership before idle expiry */
        if(g_have_key && (int32_t)(g_key_ms - last_input_ms) > 0) last_input_ms = g_key_ms;
        /* Owner decision 9 (HOLD): a selected receiver counts like playback for the idle timer - idle power-off does not
         * fire while it is up (screen-off and an explicit Shut down still work), and the countdown restarts from Return to
         * Local, not from the idle start before it (power_idle_tick clears its period while "playing"). One rule for
         * failed or uncertain states: hold while AirPlay's receiving view is up, Bluetooth receiving is selected, or
         * the player reports either receiver mode, or USB is observed, selected or reported. */
        if(power_shutdown_phase() == PW_OFF && g_take_ok)   /* never before the player's own idle power-off is confirmed off */
            power_idle_tick(now, (uint32_t)power_idle_secs(cfg_get_int("idle_off_idx", 0)), power_idle_playing(playing), last_input_ms, idle_request);
    }
    /* The owning loop must not infer these deadlines from another poll. */
    g_power_next=usb_last+1000u;
    uint32_t temperature=have_last && now-last<5000u ? last+5000u : now+5000u;
    if((int32_t)(temperature-g_power_next)<0)g_power_next=temperature;
    int secs=power_idle_secs(cfg_get_int("idle_off_idx",0));
    if(power_shutdown_phase()==PW_OFF && g_take_ok && g_idle.started && !g_idle.fired && secs>0 && !power_idle_playing(playing)){
        uint32_t expiry=g_idle.since+(uint32_t)secs*1000u;
        if((int32_t)(expiry-g_power_next)<0)g_power_next=expiry;
    }
    if(have_last && now - last < 5000u) return;
    last = now; have_last = 1;
    if(power_supported()) idle_takeover();
    int t;
    if(read_temp_tenths(&t) != 0) return;
    int s = power_temp_state(t);
    if(s != temp_state){ temp_state = s; const char *m = power_temp_msg(s); if(m) ui_toast(m); }
}
#endif
