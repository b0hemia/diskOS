/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 diskOS contributors */
#ifndef WIFISCAN_H
#define WIFISCAN_H

#include <stdint.h>

/* When to read `wpa_cli scan_results` after `wpa_cli scan`. wpa_supplicant only replaces its BSS
 * table when a scan completes (CTRL-EVENT-SCAN-RESULTS), and a scan can outlast the first-read
 * timer (per-channel dwell, slower while associated). So the list is read early for a quick first
 * paint (INTERIM), then read again when the completion event arrives, or at the cap if the event
 * is lost (FINAL). Pure and dependency-free: unit-tested off-device (tests/wifiscan_test.c).
 * Ticks are monotonic milliseconds; all comparisons are wrap-safe. */

#define WIFISCAN_FIRST_MS 2500u   /* first read, even if the scan has not reported completion */
#define WIFISCAN_CAP_MS   8000u   /* final read if the completion event never arrives */
#define WIFISCAN_RETRY_MS  500u   /* one retry after a failed final read */

enum { WIFISCAN_IDLE, WIFISCAN_FIRST, WIFISCAN_WAIT, WIFISCAN_RETRY };   /* phase */
enum { WIFISCAN_NONE, WIFISCAN_INTERIM, WIFISCAN_FINAL }; /* wifiscan_tick() result */

typedef struct {
    int      phase;
    int      done;    /* completion event seen since start */
    uint32_t start;   /* tick of wifiscan_start() */
} wifiscan_t;

void wifiscan_start(wifiscan_t *s, uint32_t now);   /* a scan was requested (restarts one in progress) */
void wifiscan_event(wifiscan_t *s);                  /* CTRL-EVENT-SCAN-RESULTS seen; ignored when idle or retrying */
void wifiscan_cancel(wifiscan_t *s);                 /* radio off / supplicant gone: forget the scan */

/* Call when due. Returns INTERIM or FINAL when scan_results should be read now, else NONE.
 * Report every FINAL read through wifiscan_finish(). */
int wifiscan_tick(wifiscan_t *s, uint32_t now);
void wifiscan_finish(wifiscan_t *s, uint32_t now, int success);

int      wifiscan_busy(const wifiscan_t *s);          /* a scan is in progress (including a final retry) */
int      wifiscan_placeholder(const wifiscan_t *s);   /* nothing read yet: show "Scanning" */
uint32_t wifiscan_due(const wifiscan_t *s);           /* next tick to call wifiscan_tick (busy only) */

#endif
