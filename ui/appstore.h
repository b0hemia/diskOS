/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* App stores, without screens: read a store's signed list, get an app from it onto the card, update and remove it. The
 * format is STORE_FORMAT.md of the app store repository.
 *
 * For the caller:
 * - Every call blocks. Run them on a worker thread, one job at a time (a second one gets APPST_BUSY); appst_cancel and
 *   the fields of appst_prog_t may be used from any thread meanwhile.
 * - Call appst_recover when the card has become ready (start, card put in, back from USB storage): it finishes or cleans
 *   up what a power cut left behind.
 * - Before capp_start call appst_may_open: it refuses a build that its store has stopped, and an app being changed now.
 * - appst_inst_t.own_sound is what the store says about the app; an app that has none can be opened as silent.
 * - Work on the card counts as a card user (sdio.h). When the card is closed for USB storage or a power-off, the job ends
 *   by itself with APPST_CARD.
 *
 * On the card: Apps/<id>.<8 digits of the store's key>/ holds the app and .store, our note of the files that came with it.
 * While something is under way there are also .store.new/ (the new files), .store.next (its note, written when all of them
 * are there: from then on the job is finished, never undone) and .store.gone (the note of an app being removed). app.json
 * goes first and comes last, so nobody can open an app that is half there. */
#ifndef DISKOS_APPSTORE_H
#define DISKOS_APPSTORE_H
#include <stddef.h>
#include <stdatomic.h>

enum {
    APPST_OK, APPST_CANCEL, APPST_BUSY,
    APPST_NET,                  /* no answer, or not found */
    APPST_CERT,                 /* the server's certificate is not valid: also when the clock of the Disc is wrong */
    APPST_KEY,                  /* the store's key is not a P-256 key */
    APPST_SIGN,                 /* the list is not signed with the store's key */
    APPST_SCHEMA,               /* the list needs a newer diskOS */
    APPST_OLDER,                /* lower than the serial or the build we have */
    APPST_LIST,                 /* the list is not valid, or larger than 256 KB */
    APPST_NONE,                 /* no saved list, or the app is not installed */
    APPST_WRONG,                /* the package is not the one in the list */
    APPST_PACKAGE,              /* the package breaks the rules, or its app.json is not valid */
    APPST_STOPPED,              /* the store has stopped this build */
    APPST_FIRMWARE,             /* the app is not for this firmware */
    APPST_OTHER,                /* the app in this place came from another store */
    APPST_SPACE,                /* not enough room on the card */
    APPST_CARD,                 /* the card is not ready, was closed meanwhile, or cannot be written */
    APPST_FULL,                 /* the list of installed apps is full or cannot be read */
    APPST_IO                    /* out of memory, or no process */
};
const char *appst_reason(int r);                    /* for the log */

typedef struct {
    const char *address;        /* https://..., with or without the last '/' */
    const char *pub;            /* text of its store.pub, as seen when the store was added */
    const char *firmware;       /* like "2.73" */
    int official;               /* the diskOS store: no other one may have that name */
} appst_store_t;

/* The texts are checked: valid UTF-8, one line, nothing invisible. NULL = not given. */
typedef struct {
    const char *id, *name, *author, *summary, *version, *url, *sha256;
    const char *licence, *source, *commit, *about, *whats_new, *category, *day;
    const char *icon;           /* a PNG of up to 4 KB in base64 */
    const char *stopped;        /* for appst_stopped */
    int build, own_sound, fits; /* fits: it runs on this firmware */
    long size;
} appst_app_t;
typedef struct {
    char key[65];               /* SHA-256 of the store's key */
    const char *name;
    long serial;
    appst_app_t *app;
    int n, skipped;             /* skipped: entries that break the rules, left out */
    char *text;                 /* what the texts point into */
} appst_list_t;

typedef struct {
    _Atomic int cancel;         /* appst_cancel */
    _Atomic int phase;          /* 0 before, 1 getting it, 2 putting it in place (cannot be cancelled) */
    _Atomic long done, total;   /* bytes */
    long long need_free;        /* APPST_SPACE: what would be needed, 0 = the card became full on the way */
} appst_prog_t;                 /* all 0 at the start */
int appst_cancel(appst_prog_t *pg);                 /* 1 = it will end with APPST_CANCEL */

/* Reads the store's list and keeps it for appst_saved. On any error the kept one stays as it was. */
int appst_fetch(const appst_store_t *st, appst_list_t *out, appst_prog_t *pg);
int appst_saved(const appst_store_t *st, appst_list_t *out);        /* the last good list, without Wi-Fi */
void appst_free(appst_list_t *l);
void appst_forget(const appst_store_t *st);                         /* the store was removed; its apps stay */

int appst_key(const char *pem, char name[65]);                       /* the name of a store's key; APPST_KEY = not one */

/* Stores the user added, besides the built-in one. The key is the one seen when it was added: another one later is refused. */
#define APPSRC_MAX 8
typedef struct { char address[304], name[100], pub[400], key[65]; } appsrc_t;
int appsrc_load(appsrc_t v[APPSRC_MAX]);            /* how many */
int appsrc_add(const appsrc_t *s);                  /* after the yes. APPST_FULL, _OTHER: its key is there already, _IO */
int appsrc_remove(const char *key);                 /* its apps stay */
/* Reads the store behind a link somebody typed, up to its signed list, and fills *out; nothing is added or kept. */
int appsrc_probe(const char *link, const char *firmware, appsrc_t *out, appst_prog_t *pg);
/* The name of the server in an address, for the question: only what a certificate stands for. */
const char *appsrc_host(const char *address, char *out, size_t cap);

typedef struct {
    char dir[512];              /* its folder; app.json in it is what capp_read wants */
    char key[65];               /* the store it came from */
    char id[32], version[20], author[132];
    int build, own_sound;
    int whole;                  /* 0 = its app.json is missing: install it again, or remove it */
} appst_inst_t;
int appst_installed(appst_inst_t *v, int cap);                      /* apps that came from a store, -1 = no card, or a job is running */
/* The entry with a newer build of this installed app that runs here and is not stopped, or NULL. */
const appst_app_t *appst_newer(const appst_list_t *l, const appst_inst_t *a);
int appst_stopped(const appst_app_t *a, int build);

/* Installs or updates. a comes from this store's list. Until all of the new version is on the card and checked, the old
 * one stays as it is. */
int appst_install(const appst_store_t *st, const appst_app_t *a, appst_prog_t *pg);
/* Removes the files that came with the app. *kept = 1: its folder stays, with files the app made itself. */
int appst_remove(const appst_inst_t *a, int *kept);
int appst_may_open(const char *path, int *own_sound); /* its program or app.json: APPST_OK, _STOPPED or _BUSY.
                                                       * *own_sound: what its store says, -1 = not from a store */
int appst_recover(void);
#endif
