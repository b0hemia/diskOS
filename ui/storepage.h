/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
/* Settings > Network > App Stores: the page for the phone, where links of app stores are added and removed. It is there only while
 * the QR code is shown, on Wi-Fi only, at an address nobody can guess. A link is only a wish: the store behind it is
 * read, then storepage_found gives it to the screen, which asks on the Disc. UI thread. */
#ifndef DISKOS_STOREPAGE_H
#define DISKOS_STOREPAGE_H
#include "appstore.h"
/* own, own_pub: address and key of the built-in store. -1 = no Wi-Fi */
int storepage_start(const char *own, const char *own_pub, const char *firmware);
void storepage_stop(void);
const char *storepage_url(void);            /* "" = it does not run */
int storepage_found(appsrc_t *out);         /* 1 = a store to ask about, handed over once */
int storepage_removed(void);                /* 1 = one was removed since the last call */
/* One request, for the tests too: fills out with the whole answer and returns its length. */
int storepage_answer(char *request, char *out, int cap);
#endif
