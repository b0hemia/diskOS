/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Third-party apps in FiiO's format (V2.73), opened by diskOS itself: the UI process stays the one fiio_init watches and
 * mq_player keeps playing and feeding the watchdog; the app runs as our child and owns the screen and touch.
 *
 * On the card: <folder>/app.json (1 to 4096 bytes) next to the program and icon.png. The installed list is the player
 * firmware's own file, so both see the same apps: a JSON array of { path (the program), name, icon, self_audio,
 * power_manage, long_press_exit } (V2.73 mq_ui 0x434cd0, 0x434df8, 0x43515c, 0x435a34). */
#ifndef DISKOS_CARDAPPS_H
#define DISKOS_CARDAPPS_H
#include <stdint.h>

#ifndef CAPP_CARD
#define CAPP_CARD "/tmp/sdcard/"
#endif
#define CAPP_MAX 64
#define CAPP_TEXT 128
typedef struct {
    char path[512];             /* the program, in its folder on the card */
    char icon[512];             /* "" = none */
    char name[CAPP_TEXT];       /* never empty: the program's name when the document has none */
    char author[CAPP_TEXT];     /* ours, not in FiiO's format; "" = not given (not kept in the installed list) */
    char version[CAPP_TEXT];
    int self_audio, power_manage, long_press_exit;
    int silent;                 /* ours: "silent": "y" = the app never opens the sound output */
    int background;             /* ours: "background": "y" = it can stay open behind the other screens, see below */
} capp_t;

enum {
    CAPP_OK, CAPP_BAD_PLACE,    /* not a plain folder on the card, or a link */
    CAPP_NO_FILE, CAPP_BAD_JSON, CAPP_BAD_PROGRAM, CAPP_NO_CARD,
    CAPP_HAS_SOUND,             /* it may open the sound output, which the player holds */
    CAPP_NO_KEYS,               /* the power key cannot be watched, so there would be no way out */
    CAPP_NO_START, CAPP_BUSY, CAPP_BAD_LIST
};
const char *capp_reason(int r);                     /* for the log */

int capp_read(const char *json_path, capp_t *out);
int capp_list(capp_t *v, int cap);                  /* installed apps, -1 = the list cannot be read */
int capp_list_add(const capp_t *a);                 /* replaces the entry with the same path */
int capp_list_remove(const char *path);
/* Apps in a folder of their own in Apps or Games on the card that are not in the installed list, by name. A store's are left
 * out, also unfinished ones: it adds them itself. -1 = the installed list cannot be read. */
int capp_found(capp_t *v, int cap);
int capp_by_hand(const char *folder);               /* no store has put this folder there */

/* One app on the screen at a time, UI thread only. */
enum { CAPP_RUNNING, CAPP_CLOSED, CAPP_CRASHED, CAPP_NOT_STARTED, CAPP_ENDED_KEY, CAPP_ENDED_CARD, CAPP_STUCK, CAPP_HIDDEN };
int capp_start(const capp_t *a, uint32_t now_ms);   /* CAPP_OK or the reason */
int capp_tick(uint32_t now_ms);                     /* CAPP_RUNNING until the app and its children are gone */
/* The App Store is an app of ours: the same program started again, with fd as its end of the connection (storewire.h).
 * It needs the card only until it has read its look (capp_store_ready). After that the caller ends it with capp_end_card
 * when the card is closed for USB storage or a power-off, so that the screen for it can be seen. */
int capp_start_store(int fd);
void capp_store_ready(void);
int capp_store_open(void);                          /* on the screen or behind another app */
void capp_store_hidden(void);                       /* the store has said so (storewire.h) */
void capp_end_card(uint32_t now_ms);
int capp_active(void);                              /* an app is open, or its power key press is not over yet */
int capp_key_fd(void);                              /* for the main loop's wait, -1 = none */

/* ---- apps in the background ----
 * An app with "background": "y" is started with the argument --diskos-fd=3: a connected socket on which single bytes go
 * both ways.
 *   diskOS: h  leave the screen: stop drawing and reading touch, then answer h. Without an answer in time the app is ended.
 *           0 to 3  comes first of all, and before every s: the picture is turned by that many quarters, clockwise. The panel is
 *              mounted upside down, so it is 2 unless the user has turned the screen.
 *           c  and 36 letters A to P: the theme's colours, for apps that want them. A letter is four bits, six letters are one
 *              colour (RRGGBB): background, buttons, text, quiet text, accent, text on the accent. It comes after the turn, and
 *              again when a colour changes while the app is open. An app without use for it can skip every byte it does not know.
 *           s  the screen is yours again: draw everything. What touch has queued meanwhile was not meant for you.
 *   app:    h  the answer. An app with nothing left to do ends itself instead. It may also leave the screen by itself so.
 *           s  please show me (a timer that has run out). A hidden one gets the screen, and s; the app that is open is asked
 *              to leave it meanwhile, if it can. An open one gets a lit screen.
 * A hidden app keeps the card like an open one: USB storage, a power-off and pulling the card end it (SIGTERM first). */
#define CAPP_BG_MAX 3
enum { CAPP_COLORS = 6 };
void capp_colors(const uint32_t rgb[CAPP_COLORS]);  /* the same, and the open app hears of a change */
void capp_turn(int quarters);                       /* for the apps that are opened or shown from now on */
int capp_bg_tick(uint32_t now_ms);                  /* 1 = one has ended */
int capp_bg_count(void);
int capp_bg_ending(void);                           /* one is being ended: tick often */
int capp_bg_fd(int i);                              /* for the main loop's wait, -1 = none */
#define CAPP_STORE_NAME "diskos-store"              /* what the App Store is called here, instead of an app.json */
int capp_bg_running(const char *json_path);         /* this app is in the background */
const char *capp_bg_wants(void);                    /* the app.json of the one that has waited longest to be shown, NULL = none */
int capp_make_room(uint32_t now_ms);                /* ask the open app to leave the screen for that one and come back after it.
                                                     * 0 = it cannot, 1 = asked, 2 = asked, and the store is to be told by you */
int capp_wants_light(int done);                     /* the open app asks for a lit screen; done = it has it */
int capp_bg_stop_id(const char *id, uint32_t now_ms);   /* apps in a folder "ID.something" (a store's); 1 = one is still there */
int capp_bg_show(const char *json_path, uint32_t now_ms);   /* it gets the screen as if it had been opened; CAPP_OK or the reason */
void capp_bg_stop(const char *json_path, uint32_t now_ms);   /* NULL = all */
/* A changed theme starts the UI again in the same process: its children stay, what we know of them goes along in the
 * environment. */
void capp_bg_keep(void);
void capp_bg_adopt(uint32_t now_ms);
#endif
