/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#ifndef DISKOS_APPICON_H
#define DISKOS_APPICON_H
#define APPICON_PX 48
#define APPICON_BYTES (APPICON_PX * APPICON_PX * 4)
/* The PNG an app brings, as B, G, R, A in px x px, with round corners like every other app's. Any PNG up to 256 KB
 * and 512 x 512. 0 = read. For a file on the card the caller holds the card. */
int appicon_read(const char *path, int px, unsigned char *out);
/* The same from memory, px x px. */
int appicon_make(const unsigned char *png, int n, int px, unsigned char *out);
#endif
