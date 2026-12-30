/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* diskOS's side of the App Store: answers the store program (storewire.h) and does the work (appstore.h) in one worker
 * thread. UI thread only; no call waits. */
#ifndef DISKOS_STORELINK_H
#define DISKOS_STORELINK_H
#include "cardapps.h"
#include <stdint.h>

#define STORELINK_EXEC CAPP_STORE_NAME       /* for app_launch */
int storelink_exists(void);                 /* 0 = this build has no store: nothing of it is shown, and nothing runs */
/* Makes the connection. Returns the store's end for capp_start_store, to be closed after it; -1 = no. */
int storelink_open(int rotation, uint32_t accent, int dark);
void storelink_hide(int on);                /* it leaves the screen for another app (capp_store_hidden follows), or gets it back */
int storelink_home(void);                   /* 1 = it was closed with a swipe to Home, told once */
int storelink_add(void);                    /* 1 = the store that just closed wants Add App shown, told once */
void storelink_close(void);                 /* the store is gone: what it asked for is cancelled where that is possible */
int storelink_fd(void);                     /* for the main loop's wait, -1 = none */
/* Each turn of the main loop. 1 = the apps on the card or the number of updates changed after the store had closed.
 * It also finishes or cleans up what a power cut left on a card, once for each card. */
int storelink_tick(uint32_t now_ms, int online, int dark);
/* 1 = the worker may change any app on the card now, so none is opened: ask on the UI thread right before the start. The
 * other way round no such work begins while an app is open, and a queue ends with the store that holds it. An app in the
 * background is ended before the store changes that same app. */
int storelink_busy(void);
/* What the store says of an app on the card, by its folder: 'g' a game, 't' a tool, 0 = nothing. */
int storelink_kind(const char *dir);
const char *storelink_key(void);
const char *storelink_address(void);        /* the built-in store, and the stock firmware as stores write it, like "2.73" */
const char *storelink_firmware(void);
int storelink_updates(void);                /* apps with an update in the last list we have */
#endif
