/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Power settings and the SD-safe shutdown, on top of the stock V2.57 player's own backends.
 *
 * Stock facts (V2.57 mq_player / mq_ui):
 *   0806  Sleep timer, seconds, runtime only. The player's 1 s thread shuts the device down (its power-off routine at
 *         0x4e6f0c, ending in `poweroff -f`) once the timer has counted past the value.
 *   0664  Idle poweroff, seconds (SYSCONFIG.POWER_SAVE). Stock menu: Off, 5, 10, 30, 60, 90, 120 minutes.
 *         diskOS NEVER lets the player run this: the player's idle path kills mq_ui and powers off with no sync, which
 *         can corrupt the SD card (data lost 2026-09-21). diskOS runs the same idle timer itself (below) and powers off
 *         through the SD-safe sequence; at startup it records the user's stock value (cfg stock_power_save) and sends 0664 = 0.
 *   0808  Charging optimization on/off (SYSCONFIG.CHARGE_PROTECT); the player's battery task stops charging at 80%.
 * The player's power-off routine kills mq_ui and calls poweroff without any sync of its own, so diskOS closes its own
 * SD writers and syncs first, then uses 0806 as the trigger. */
#ifndef DISKOS_POWER_H
#define DISKOS_POWER_H
#include <stddef.h>
#include <limits.h>
#include <stdint.h>

/* Stock player's "resumed at boot" marker: left behind, the next boot treats it as a crash and drops MEMORY_PLAY. */
#ifndef POWER_RESUME_FLAG
#define POWER_RESUME_DIR  "/usr/data/fiio"
#define POWER_RESUME_FLAG POWER_RESUME_DIR "/memory_playing_flag"
#endif

/* ---- option tables and frames (pure) ---- */
#define POWER_IDLE_N 7
int  power_idle_secs(int idx);                      /* option index -> seconds (0 = off), -1 if out of range */
int  power_idle_idx_from_secs(int secs);            /* SYSCONFIG.POWER_SAVE seconds -> option index, -1 if not an option */
const char *power_idle_label(int idx);
int  power_frame_idle(char *buf, size_t n, int idx);       /* "0664000C%04X"; 0 ok, -1 bad idx */
int  power_frame_charge(char *buf, size_t n, int on);      /* "0808000C000<0|1>" */
int  power_frame_sleep(char *buf, size_t n, int secs);     /* "0806000C%04X", secs 0..0xFFFF */
/* Send through `send` (ipc_send_cmd in the product); 0 = sent, -1 = not sent. */
int  power_apply_charge_via(int (*send)(const char *), int on);
/* Stock temperature state from the fuel gauge's tenths of a degree: 0 normal, 1 too high (>= 55.1 C), 2 too low (< 0 C). */
int  power_temp_state(int tenths_c);
const char *power_temp_msg(int state);

/* Charging, one rule for every consumer (Home bolt, the idle power-off hold, the "Idle & Charging" art prewarm).
 * report: the stock player's own charging report (aa1f, ipc.h) in this player generation: -1 none yet, 0, 1.
 * current_now: the gauge's current_now (POWER_CURRENT_UNREADABLE = no reading), which reads 0 at full charge and at the
 * Charging Limit. A negative reading is a reading (not charging); whether this gauge ever reports one is UNVERIFIED.
 * The report wins once one has arrived; before that the old rule current_now > 0. Returns 1 charging, 0 not charging,
 * -1 unknown (no report and no reading). The report is one bit: 0 also means "cable in, battery full or held at the
 * Charging Limit", which it cannot tell apart from "no cable". */
#define POWER_CURRENT_UNREADABLE LONG_MIN
int  power_charging_decide(int report, long current_now);

/* SYSCONFIG.POWER_SAVE / CHARGE_PROTECT, read-only: value, or -1 when unreadable (missing, locked, NULL). */
int  power_read_sysconfig(const char *db_path, const char *column);

/* Battery policy: 2 percentage points of charging hysteresis (12/7 to rearm 10/5).
 * Unknown/out-of-range samples cancel empty countdowns; never infer empty from a read failure.
 * A zero sample is fresh for 6 s (two normal 3 s polls). Timestamps use unsigned wrap arithmetic. */
enum { PW_BAT_LOW10 = 1, PW_BAT_LOW5 = 2, PW_BAT_FULL = 4 };
typedef struct {
    unsigned warned;
    int full, charging_seen, counting, fired;
    uint32_t started, sampled;
} pw_battery_t;
int power_battery_sample(pw_battery_t *s, uint32_t now, int capacity, int charging);
int power_battery_seconds(const pw_battery_t *s, uint32_t now);
int power_battery_due(pw_battery_t *s, uint32_t now, int turn_off_now);
/* Shutdown veto only: positive fresh current cancels; POWER_CURRENT_UNREADABLE is unknown (-1); zero or negative
 * (discharging) falls back to state.
 * The charging icon continues to use power_charging_decide(). */
int power_battery_charging_decide(int state, long current_now);

/* ---- idle power-off, run by diskOS (never by the player) ---- */
/* Idle = not playing AND no touch/key input for limit_secs. Call often. Returns 1 exactly once per idle period, when the
 * period ends; `request` (power_shutdown_request in the product) is then called, and if it fails (-1) the period restarts
 * so it is tried again later. `last_input_ms` is a lv_tick timestamp of the latest touch or key. */
int  power_idle_tick(uint32_t now_ms, uint32_t limit_secs, int playing, uint32_t last_input_ms, int (*request)(void));
void power_idle_reset(void);
enum { POWER_HOLD_RECEIVER = 1u << 0, POWER_HOLD_CAST = 1u << 1, POWER_HOLD_AIRPLAY = 1u << 2, POWER_HOLD_EXTERNAL = 1u << 3,
       POWER_HOLD_CHARGEOFF = 1u << 4, POWER_HOLD_APP = 1u << 5 };   /* CHARGEOFF: stock charge-off mode (below); stock holds its own idle timer on USB */
/* UI thread only. Each source releases only its own hold. */
void power_set_hold(unsigned source, int on);
/* Takeover: the player's own idle power-off (unsynced kill) must be off before diskOS's idle timer may run. One step of the
 * retry loop, called every few seconds and reset (power_takeover_reset) on a new ipc generation:
 *   first: read POWER_SAVE; if it is on, record its seconds in *stock_secs (never touches diskOS's own setting); ALWAYS send 0664 = 0 (even when it reads 0 or
 *          is unreadable: the running player may not match the database); a failed send restores *stock_secs, returns -1.
 *   next:  re-read POWER_SAVE (0664 calls the player's config setter, so it must now read 0): 0 = CONFIRMED (returns 1);
 *          on = send again next step; unreadable = keep waiting. Returns 0 while unconfirmed. */
typedef struct { int sent; } pw_take_t;
void power_takeover_reset(pw_take_t *t);
int  power_takeover_step(pw_take_t *t, int (*read_secs)(void), int (*send)(const char *), int *stock_secs);

/* ---- sleep timer expiry decision (pure) ---- */
#define POWER_SLEEP_PAUSE 0
#define POWER_SLEEP_SHUTDOWN 1
typedef enum { PW_SLEEP_WAIT, PW_SLEEP_PAUSE, PW_SLEEP_DISARM, PW_SLEEP_SHUTDOWN } pw_sleep_act_t;
/* armed_ms 0 = not armed. `guarded` = a recent seek makes the play state unreliable: it only holds a PAUSE back (a pause is
 * a toggle), never a shutdown. A shutdown fires whether or not audio is playing, as stock's does. */
pw_sleep_act_t power_sleep_decide(uint32_t armed_ms, uint32_t elapsed_ms, int guarded, int playing, int action);

/* ---- SD-safe shutdown ---- */
/* PW_PROTECTED keeps admission closed. An unconfirmed 0806 cancel is retried while its generation is current.
 * A checked close also holds across UI and player restarts if it cannot prove the original mount is writable. */
typedef enum { PW_OFF, PW_DRAIN, PW_SYNC, PW_HANDOFF, PW_PROTECTED } pw_phase_t;
typedef struct power_ops {
    void     (*quiesce_begin)(void *ctx);        /* close SD admission (new writers/leases refused), stop scans and decoders */
    int      (*drained)(void *ctx);              /* 1 once every admitted reader and writer has finished */
    void     (*quiesce_end)(void *ctx);          /* reopen SD admission */
    int      (*sync_start)(void *ctx);           /* start `sync`; 0 ok, -1 could not */
    int      (*sync_poll)(void *ctx);            /* 0 still running, 1 exited 0, -1 failed */
    void     (*sync_kill)(void *ctx);
    int      (*send)(void *ctx, const char *frame);   /* player frame; 0 = sent */
    uint32_t (*now_ms)(void *ctx);
    void     (*toast)(void *ctx, const char *msg);
    void     *ctx;
    void     (*end_beams)(void *ctx);            /* optional (NULL ok), after ctx: end a Cast / AirPlay session cleanly */
    void     (*failed)(void *ctx);               /* optional (NULL ok): a keep_closed (battery) shutdown failed closed */
} power_ops_t;
#define POWER_DRAIN_MS   8000u    /* writers get this long to finish */
#define POWER_SYNC_MS   15000u
#define POWER_CANCEL_RETRY_MS 2000u
#define POWER_ANNOUNCE_DRAIN_MS 1500u   /* player-announced power-off: the player kills us ~3 s after the frame, so drain gets this long, then sync runs anyway */
#define POWER_HANDOFF_MS 20000u   /* after the player is told to power off, this long before we call it failed */
#define POWER_HANDOFF_BAD_MS 1000u    /* or once the player has not been seen for this long without a break (one bad look proves nothing) */
typedef enum { PW_CLOSE_READY, PW_CLOSE_BUSY, PW_CLOSE_USB, PW_CLOSE_HELD, PW_CLOSE_LOCAL } pw_close_start_t;
typedef struct {
    power_ops_t base;                         /* admission, clock, notices and timer cancel */
    pw_close_start_t (*reserve)(void *ctx);    /* ownership and the boot-scoped hold */
    int (*valid)(void *ctx);                   /* 1 current, 0 invalid, 2 player not seen (handoff only), -1 pending announcement */
    int (*start)(void *ctx, int restore);      /* close/restore worker; 0 started */
    int (*poll)(void *ctx);                    /* 0 running, SD_CLOSE_* once reaped */
    void (*cancel)(void *ctx);                /* request cancellation, keep ownership until reaped */
    int (*verify)(void *ctx, int result);     /* fresh mount and ownership check */
    int (*terminal)(void *ctx, int restart);  /* 0 handed off, -1 failed */
    int (*reopen)(void *ctx);                 /* original mount verified rw; drops persistent hold */
    void (*leaving)(void *ctx, int restart);
    void (*release)(void *ctx);              /* optional, after final proof or worker collection */
} power_close_ops_t;
#define POWER_CLOSE_DRAIN_MS 10000u
int power_close_begin(const power_close_ops_t *ops, int restart, int battery);
int  power_shutdown_begin(const power_ops_t *ops);   /* 0 started, -1 already running or ops incomplete */
pw_phase_t power_shutdown_tick(void);                /* call often; PW_OFF when idle or finished-with-failure */
pw_phase_t power_shutdown_phase(void);
/* The player announced its own power-off or reboot (aa03 value 0000; see ipc.c) in player generation `gen`. It then runs sleep 3,
 * killall -9 mq_ui, poweroff -f with no sync of its own and cannot be cancelled, so this uses the warning to close the card:
 * the same sequence as above (admission closed first, then drain, then `sync`), minus the 0806 hand-off (the player is already
 * powering off) and minus any reopening of the card or cancel when a step fails (nothing is unmounted or deleted; a failure
 * leaves the card CLOSED, PW_PROTECTED, until the player restarts). Acts once per `gen`; later calls for the same gen return 0.
 * If a shutdown is already running (sleep timer, idle, Shut down) it is joined, not restarted: it only loses its
 * reopen/cancel-on-failure behaviour. Returns 1 when it started the sequence, 0 otherwise, -1 when ops are incomplete. */
int  power_shutdown_announced(const power_ops_t *ops, unsigned gen);
void power_shutdown_new_generation(void);            /* recover legacy holds; a checked close keeps its own hold */

/* ---- power-key hold: charge-off mode (aa03 value 0002) and the power-key shutdown screen ----
 * Stock (see the ipc.c aa03 comment): a power-key hold on USB power, the first since the
 * player started, puts the player in charge-off mode (aa03 0002): playback closed, the Disc keeps running until the cable
 * is pulled or the key is held again, which then run the normal power-off (aa03 0000). Stock mq_ui shows a full-screen
 * charging state with no buttons. diskOS shows the shared dialog "Charging" / "Charged" + battery % + how to turn off,
 * over a scrim that takes every touch, until the player restarts or the power-off takes over.
 *
 * Two compile-time switches, both set to today's behaviour:
 *   POWER_CHARGEOFF_CLOSES_CARD  0: the card stays open in charge-off mode; the 0000 path closes it within the player's
 *                                   ~3 s warning, as on a battery hold.
 *                                1: at 0002 the card is closed (admission shut, drain, `sync`) and stays closed until the
 *                                   player restarts. On 0000 the announced shutdown still closes admission and runs its
 *                                   own bounded drain and flush; the earlier charge-off flush may have finished, failed,
 *                                   or still be running.
 *   POWER_KEY_UI_ON_V240         0: the charge-off dialog and the lit power-key shutdown run on V2.57 only (V2.40 shows
 *                                   what it showed before). 1: also on V2.40, whose player has the same branch
 *                                   (mq_player V2.40 0x4de940-0x4de974, 0x4deb94-0x4debe4); V2.40's UI side is not traced. */
#ifndef POWER_CHARGEOFF_CLOSES_CARD
#define POWER_CHARGEOFF_CLOSES_CARD 0
#endif
#ifndef POWER_KEY_UI_ON_V240
#define POWER_KEY_UI_ON_V240 0
#endif
/* Pure: what one charge-off poll does. n = ipc_chargeoff_announced() count in player generation gen. */
typedef struct { int have, active; unsigned gen, seen; } pw_chargeoff_t;
enum { PW_CHG_NONE = 0, PW_CHG_ENTER = 1, PW_CHG_LEAVE = 2 };
int  power_chargeoff_step(pw_chargeoff_t *s, unsigned n, unsigned gen, int supported);
/* The card in charge-off mode (only with POWER_CHARGEOFF_CLOSES_CARD): close admission, wait until every admitted writer
 * has drained (no deadline: charge-off can last hours, and the 0000 power-off runs its own bounded drain), `sync`, then
 * stay closed; nothing reopens it but power_shutdown_new_generation. A failed step also stays closed. A shutdown that is
 * already running has closed admission itself: the hold is still taken, so its failure (pw_fail) cannot reopen the card.
 * Refused (-1) when already held or ops are incomplete. The ops' sync functions must not share state with the shutdown
 * sequence's. */
typedef enum { PW_CHG_CARD_OPEN, PW_CHG_CARD_DRAIN, PW_CHG_CARD_SYNC, PW_CHG_CARD_CLOSED } pw_chg_card_t;
int  power_chargeoff_card_begin(const power_ops_t *ops);
pw_chg_card_t power_chargeoff_card_tick(void);
pw_chg_card_t power_chargeoff_card_state(void);
/* Set by the player-announced power-off poll when it started the sequence with diskOS's panel dark on a firmware where
 * the power-key screen runs: the main loop lights the panel for the closing animation (stock always shows its
 * "Shutting down..." screen lit). Read-and-clear. A shutdown diskOS requested (sleep timer, idle, battery) never sets it. */
int  power_take_shutdown_wake(void);

#ifndef POWER_CORE_ONLY
/* product wiring (main.c / settings.c): real SD quiesce, `sync` child, ipc_send_cmd, toast */
int  power_apply_charge(int on);
/* The one "is it charging" answer: power_charging_decide() of the stock report (ipc_charge_snapshot) and
 * /sys/class/power_supply/cw221X-bat/current_now, read on every call. Any thread. *current_now (when not NULL) gets the
 * reading, *report the report state, for logging. */
int  power_charging(long *current_now, int *report);
int  power_shutdown_request(void);
int  power_restart_request(void);
void power_close_show_pending(void);
int power_close_polling(void);
int power_sd_children_pending(void);
int ui_sd_close_usb_busy(void);
int ui_sd_close_mount_idle(void);
pw_close_start_t ui_sd_close_reserve_mount(void);
int ui_sd_close_player(long *pid, unsigned long long *start);

/* UI thread, using the existing 3 s status poll; these run during playback and screen-off too. */
int power_battery_capacity(void);   /* percent, -1 when missing/malformed/out of range */
void power_battery_observe(int capacity, int charging);
void power_battery_tick(void);
int power_battery_shutdown_with(const power_ops_t *o, int screen_lit);
/* Legacy drain/flush plus the animation, used by the host display harness. */
int  power_shutdown_request_with(const power_ops_t *o, int screen_lit);
/* Main loop, every pass: when the player has announced a power-off (ipc_poweroff_announced), run power_shutdown_announced once
 * per player generation with the real SD quiesce, `sync` child and beam end. Never on aa03 value 0002 (charge-off mode, ipc.h). */
void power_poll_player_poweroff(void);
int  power_shutdown_announced_with(const power_ops_t *o, int screen_lit, unsigned gen);   /* + the closing animation when it started */
int  power_key_ui_supported(void);   /* V2.57, or V2.40 with POWER_KEY_UI_ON_V240: charge-off mode and its dialog */
int  power_off_lit_supported(void);  /* the same firmware and V2.73: a dark panel is lit for the player's own power-off */
/* Main loop, every pass, right after power_poll_player_poweroff and before input, the sleep timer and power_tick: enter
 * charge-off mode on a new aa03 0002 (dialog, idle hold, queued beam starts and Return to Disc dropped, beams end, the card
 * per the switch), leave it when the player restarts. A generation the power-off poll has not processed yet waits for the
 * next pass. Returns PW_CHG_ENTER on the pass that entered (the main loop then lights the panel), PW_CHG_LEAVE, or
 * PW_CHG_NONE. */
int  power_chargeoff_poll(void);
/* Status poll (3 s): the dialog's battery percentage (-1 = unreadable, the last value stays). */
void power_chargeoff_observe(int capacity);
int  power_chargeoff_active(void);   /* the dialog is up: a modal for the screen manager and OTA, no keyboard keep-awake */
/* Build (or update) the charge-off dialog for `capacity` percent; also used by the host render harness. */
void power_chargeoff_show(int capacity);
uint32_t power_next_deadline(void);
void power_tick(uint32_t last_input_ms, int playing);   /* main loop: shutdown state machine, idle timer, temperature notice */
void power_note_input(void);    /* a physical key was pressed (volume) */
int  power_supported(void);     /* the stock backends above are mapped for this firmware (V2.57) */
void power_startup_mirror(void);/* copy the player's own values into cfg (idle_off_idx, charge_protect) */
#endif
#endif
